//! CAD tools: build a build123d part from the agent's project, measure a finished part and look at it.
//!
//! All three run the CAD worker, a child process (`workers/cad`) started with `kill_on_drop` and a hard time limit,
//! which prints one JSON line. A build writes the `.step` and `.stl` next to the source (a design of several parts: one
//! `.stl` per part). The STL and the design card's data are kept in the blob store, so the viewer and the print request
//! can refer to them by hash.

use super::{ToolDeps, failed, parse_input, viewer};
use crate::workspace;
use crate::{Tool, ToolContext, ToolError};
use async_trait::async_trait;
use bytes::Bytes;
use physical_store::BlobStore;
use physical_types::permissions::Capability;
use serde::Deserialize;
use serde_json::{Value, json};
use std::ffi::OsString;
use std::path::{Path, PathBuf};
use std::process::Stdio;
use std::sync::Arc;
use std::time::Duration;

/// Where the CAD worker lives: a python to run and the `cad_build.py` script it runs.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct CadConfig {
    pub python: PathBuf,
    pub script: PathBuf,
}

/// Hard limit for one run of the worker, from start to exit. The worker's own `--timeout-s` is checked between steps only.
pub const WORKER_TIMEOUT: Duration = Duration::from_secs(180);
/// How much of the worker's stderr is kept for an error message.
const STDERR_TAIL_BYTES: usize = 4096;

/// Most pictures one call draws, and most files it reads besides the part. The worker checks the views themselves.
const MAX_VIEWS: usize = 4;
const MAX_OTHER_FILES: usize = 8;

/// The CAD worker and how long it may run.
#[derive(Clone)]
struct Worker {
    cad: CadConfig,
    timeout: Duration,
}

pub struct CadBuild {
    blobs: Arc<dyn BlobStore>,
    worker: Worker,
}

impl CadBuild {
    pub fn new(deps: &ToolDeps) -> Self {
        Self {
            blobs: deps.blobs.clone(),
            worker: Worker::new(deps),
        }
    }

    async fn keep(&self, data: Vec<u8>, name: String, media: &str) -> Result<String, ToolError> {
        self.blobs
            .put(Bytes::from(data), Some(name), Some(media.into()))
            .await
            .map(|blob| blob.sha256)
            .map_err(|e| failed("Could not store the result", e))
    }

    #[cfg(test)]
    pub(crate) fn with_timeout(mut self, timeout: Duration) -> Self {
        self.worker.timeout = timeout;
        self
    }
}

#[derive(Deserialize)]
struct CadInput {
    source: String,
    name: Option<String>,
    #[serde(default)]
    views: Vec<String>,
}

/// The last `max` bytes of `bytes`, as text, starting at a character boundary.
fn tail(bytes: &[u8], max: usize) -> String {
    let start = bytes.len().saturating_sub(max);
    String::from_utf8_lossy(&bytes[start..]).trim().to_string()
}

/// `40`, `2.5`, `2.97`: at most two decimals, no trailing zeros.
fn num(x: f64) -> String {
    let s = format!("{x:.2}");
    s.trim_end_matches('0').trim_end_matches('.').to_string()
}

/// The flat summary the viewer shows: label to string or number. A design of several parts has no mesh of its own.
fn summary(v: &Value) -> Value {
    let size: Vec<f64> = v["bbox"]["size"]
        .as_array()
        .map(|a| a.iter().filter_map(Value::as_f64).collect())
        .unwrap_or_default();
    let size = if size.len() == 3 {
        format!("{} x {} x {} mm", num(size[0]), num(size[1]), num(size[2]))
    } else {
        "unknown".into()
    };
    let yes_no = |key: &str| if v[key] == json!(true) { "yes" } else { "no" };
    let count = |key: &str| v[key].as_array().map_or(0, Vec::len);
    let mut out = json!({
        "size": size,
        "volume": format!("{} cm3", num(v["volume_mm3"].as_f64().unwrap_or(0.0) / 1000.0)),
        "solid_mass_pla": format!("{} g (upper bound)", num(v["solid_mass_pla_g"].as_f64().unwrap_or(0.0))),
        "warnings": count("warnings"),
    });
    if v["parts"].is_array() {
        out["parts"] = json!(count("parts"));
        out["clashes"] = json!(count("clashes"));
    } else {
        out["triangles"] = v["triangles"].clone();
        out["solids"] = v["solids"].clone();
        out["watertight"] = json!(yes_no("watertight"));
        out["valid"] = json!(yes_no("valid"));
    }
    out
}

/// The worker's JSON line: the last non-empty line of its stdout.
fn last_json_line(stdout: &str) -> Option<Value> {
    let line = stdout.lines().rev().find(|l| !l.trim().is_empty())?;
    serde_json::from_str(line.trim()).ok()
}

/// What went wrong, from a report that is not `ok`: the error, the end of the traceback and what the script printed.
fn reason(report: &Value) -> String {
    let text = |key: &str| report[key].as_str().unwrap_or("").trim();
    let mut msg = match text("error") {
        "" => "unknown error.".to_string(),
        error => format!("{error}."),
    };
    for (title, key) in [
        ("Traceback (end)", "traceback_tail"),
        ("The script printed", "output"),
    ] {
        if !text(key).is_empty() {
            msg.push_str(&format!("\n{title}:\n{}", text(key)));
        }
    }
    msg
}

fn views_arg(views: &[String]) -> Result<OsString, ToolError> {
    if views.is_empty() || views.len() > MAX_VIEWS {
        return Err(ToolError::InvalidInput(format!(
            "Give 1 to {MAX_VIEWS} `views`, not {}.",
            views.len()
        )));
    }
    Ok(json!(views).to_string().into())
}

fn views_schema(purpose: &str) -> Value {
    json!({
        "type": "array",
        "items": {"type": "string"},
        "minItems": 1,
        "maxItems": MAX_VIEWS,
        "description": format!(
            "{purpose} Each is `front`, `back`, `left`, `right`, `top`, `bottom`, `iso`, `iso_back`, `iso_below`, or \
             a cut through the part such as `x=10`, `y=0` or `z=2.5` (millimetres; the cut material is red)."
        )
    })
}

/// A finished part the agent names: a STEP file in its project.
async fn step_file(ctx: &ToolContext, requested: &str) -> Result<PathBuf, ToolError> {
    let path = workspace::resolve_existing(&ctx.roots, requested).await?;
    let is_step = path
        .extension()
        .and_then(|e| e.to_str())
        .is_some_and(|e| e.eq_ignore_ascii_case("step") || e.eq_ignore_ascii_case("stp"));
    if !is_step {
        return Err(ToolError::InvalidInput(format!(
            "`{requested}` is not a STEP file. `cad_build` writes a `.step` next to the part's source; pass that one."
        )));
    }
    Ok(path)
}

/// `flag file` for each file, for a list the agent gives.
async fn step_files(
    ctx: &ToolContext,
    flag: &str,
    requested: &[String],
) -> Result<Vec<OsString>, ToolError> {
    if requested.len() > MAX_OTHER_FILES {
        return Err(ToolError::InvalidInput(format!(
            "At most {MAX_OTHER_FILES} other files at once, not {}.",
            requested.len()
        )));
    }
    let mut args = Vec::new();
    for file in requested {
        args.extend([flag.into(), step_file(ctx, file).await?.into()]);
    }
    Ok(args)
}

impl Worker {
    fn new(deps: &ToolDeps) -> Self {
        Self {
            cad: deps.cad.clone(),
            timeout: WORKER_TIMEOUT,
        }
    }

    /// Run the worker and return its report, which says itself whether it is `ok`.
    async fn run(&self, args: Vec<OsString>) -> Result<Value, ToolError> {
        let mut cmd = tokio::process::Command::new(&self.cad.python);
        cmd.arg(&self.cad.script)
            .args(args)
            .arg("--timeout-s")
            .arg(self.timeout.as_secs().max(1).to_string())
            .stdin(Stdio::null())
            .stdout(Stdio::piped())
            .stderr(Stdio::piped())
            .kill_on_drop(true);
        #[cfg(unix)]
        cmd.process_group(0);

        let child = cmd.spawn().map_err(|e| {
            ToolError::Failed(format!(
                "Could not start the CAD worker ({}): {e}. The server config's `[cad]` section must point \
                 at a python and the `cad_build.py` script; `workers/cad/setup.sh` creates the python.",
                self.cad.python.display()
            ))
        })?;
        let pid = child.id();

        // Dropping the future (on timeout) drops the child, and `kill_on_drop` kills it.
        let output = match tokio::time::timeout(self.timeout, child.wait_with_output()).await {
            Err(_) => {
                kill_group(pid);
                return Err(ToolError::Failed(format!(
                    "The CAD worker ran longer than {} s and was killed. Look for something very slow (a large \
                     fillet or boolean on many faces, a huge loop) and simplify it.",
                    self.timeout.as_secs()
                )));
            }
            Ok(Err(e)) => return Err(failed("The CAD worker failed while running", e)),
            Ok(Ok(out)) => out,
        };

        let mut report =
            last_json_line(&String::from_utf8_lossy(&output.stdout)).ok_or_else(|| {
                ToolError::Failed(format!(
                    "The CAD worker did not report a result (exit status {}). Its stderr ends with:\n{}",
                    output.status,
                    tail(&output.stderr, STDERR_TAIL_BYTES)
                ))
            })?;
        if !output.status.success() {
            report["ok"] = json!(false);
        }
        Ok(report)
    }

    /// Run a command that only reads finished parts.
    async fn read(&self, args: Vec<OsString>) -> Result<Value, ToolError> {
        let report = self.run(args).await?;
        if report["ok"] != json!(true) {
            return Err(ToolError::Failed(reason(&report)));
        }
        Ok(report)
    }
}

#[cfg(unix)]
fn kill_group(pid: Option<u32>) {
    let Some(pid) = pid.and_then(|p| i32::try_from(p).ok()).filter(|p| *p > 1) else {
        return;
    };
    // SAFETY: kill(2) with a negative pid signals the child's process group (created with process_group(0)).
    unsafe {
        libc::kill(-pid, libc::SIGKILL);
    }
}

#[cfg(not(unix))]
fn kill_group(_pid: Option<u32>) {}

#[async_trait]
impl Tool for CadBuild {
    fn name(&self) -> &str {
        "cad_build"
    }
    fn description(&self) -> &str {
        "Build a 3D part, or a design of several parts, from a build123d Python file in your project. Use it after every change to the source. \
         The source is an absolute path to a `.py` file in your project, such as \
         `/home/me/Repos/bracket/cad/bracket/bracket.py`; the script must assign the finished shape to `result` \
         (or define a single Part, Compound or Solid at module level). Dimensions are in millimetres. On success \
         the `.step` and `.stl` are written next to the source (named after the file, or `name` if given). Check \
         the result against what you meant: `warnings`; `holes` and `cylinders` with their size, depth and \
         position as built; and after an edit `change`, which says where material was added or removed since the \
         last build and which holes went or came (`same_shape` means your edit did nothing). `output` is what the \
         script printed, so print the values you want to know, and `assert` the dimensions the person gave you. \
         Pass `views` to get a picture as well. The result also has the bounding box, volume, solid count, \
         `valid` and `watertight` flags and an upper bound of the PLA mass. On failure the error includes the \
         Python traceback: fix the script and build again. A build is stopped after 180 seconds.\n\n\
         SEVERAL PARTS: `result = Compound(children=[...])`, each child with a `label` (and a `color`), drawn \
         flat on z=0 as it prints and then placed with `Pos`/`Rot`; place one shape several times for copies. You \
         get `parts` (each with its own numbers and `stl`), `plate` (one `.stl` with every printed part side by \
         side, so they are one print) and `clashes`: parts that overlap, at rest or during a move. The source can \
         also hold these lists, in the same named dimensions, for the person's design card:\n\
         `moves = [{\"name\": \"Open the lid\", \"parts\": [{\"part\": \"lid\", \"turn\": 110, \"at\": (0, 28, 25), \
         \"axis\": (1, 0, 0)}]}]`: how it works. An entry has `turn` (degrees) with `at` and `axis`, or `slide` \
         (x, y, z), or `frames` (Locations) for any other path; `during` (0, 0.5) limits it to a share of the move. \
         A part is a label or the placed object, or a list of them. For a chain, list the far joint first.\n\
         `steps = [{\"add\": \"lid\", \"from\": (0, 0, 40), \"text\": \"Set the lid on the hinge.\"}]`: how a person puts \
         it together; `from` is where the part comes from.\n\
         `buy = [{\"name\": \"M3 x 10 screw\", \"count\": 4}]` and `tools = [\"2 mm hex key\"]`. A part whose label is in \
         `buy` is not printed.\n\
         `print_as = {\"pin\": Rot(0, 90, 0)}`: turn a part that is not drawn as it prints.\n\
         `design_sha256` is for `show_card`."
    }
    fn input_schema(&self) -> Value {
        json!({
            "type": "object",
            "required": ["source"],
            "properties": {
                "source": {
                    "type": "string",
                    "description": "Absolute path to the build123d .py file in your project, e.g. `/home/me/Repos/bracket/cad/bracket/bracket.py`."
                },
                "name": {
                    "type": "string",
                    "pattern": "^[A-Za-z0-9_-]{1,64}$",
                    "description": "Optional base name for the output files. Letters, digits, `_` and `-`. Defaults to the source file's name."
                },
                "views": views_schema("Views to draw, all in one picture.")
            },
            "additionalProperties": false
        })
    }
    fn capability(&self) -> Capability {
        Capability::RunCad
    }
    async fn call(&self, ctx: &ToolContext, input: Value) -> Result<Value, ToolError> {
        let input: CadInput = parse_input(self.name(), input)?;

        if let Some(name) = &input.name {
            let ok = !name.is_empty()
                && name.len() <= 64
                && name
                    .bytes()
                    .all(|b| b.is_ascii_alphanumeric() || b == b'_' || b == b'-');
            if !ok {
                return Err(ToolError::InvalidInput(format!(
                    "`name` `{name}` is not usable. Use 1 to 64 letters, digits, `_` or `-`, or leave it out."
                )));
            }
        }

        let source = workspace::resolve_existing(&ctx.roots, &input.source).await?;
        if source.extension().and_then(|e| e.to_str()) != Some("py") {
            return Err(ToolError::InvalidInput(format!(
                "`{}` is not a .py file. `cad_build` builds build123d Python sources only.",
                input.source
            )));
        }
        let out_dir: &Path = source
            .parent()
            .ok_or_else(|| ToolError::Failed("The source file has no folder.".into()))?;
        workspace::ensure_writable(out_dir).await?;

        let mut args: Vec<OsString> = vec!["--source".into(), source.clone().into()];
        args.extend(["--out-dir".into(), out_dir.into()]);
        if let Some(name) = &input.name {
            args.extend(["--name".into(), name.into()]);
        }
        if !input.views.is_empty() {
            args.extend(["--views".into(), views_arg(&input.views)?]);
        }
        // The card's data is for the server, not a file for the project.
        let aside = tempfile::tempdir().map_err(|e| failed("Could not make a folder", e))?;
        let design = aside.path().join("design.json");
        args.extend(["--design".into(), design.clone().into()]);
        let report = self.worker.run(args).await?;
        if report["ok"] != json!(true) {
            return Err(ToolError::Failed(format!(
                "The part did not build: {}\nFix the source and call `cad_build` again.",
                reason(&report)
            )));
        }

        let stem = report["name"].as_str().unwrap_or("part").to_string();
        let mut out = report.clone();
        out["summary"] = summary(&report);
        if let Some(stl) = report["stl"].as_str() {
            let stl = tokio::fs::read(stl).await.map_err(|e| {
                ToolError::Failed(format!("The CAD worker wrote no readable STL: {e}"))
            })?;
            let sha = self.keep(stl, format!("{stem}.stl"), "model/stl").await?;
            out["viewer"] = viewer("model", &sha);
            out["stl_sha256"] = json!(sha);
        } else if !report["parts"].is_array() {
            return Err(ToolError::Failed(
                "The CAD worker reported success without an STL file.".into(),
            ));
        }
        // Missing when it could not be drawn; the report's `note` says why, and the part itself is fine.
        if let Ok(data) = tokio::fs::read(&design).await {
            let sha = self
                .keep(data, format!("{stem}.design.json"), "application/json")
                .await?;
            out["design_sha256"] = json!(sha);
        }
        Ok(out)
    }
}

/// Measures a finished part.
pub struct CadInspect(Worker);

impl CadInspect {
    pub fn new(deps: &ToolDeps) -> Self {
        Self(Worker::new(deps))
    }
}

#[derive(Deserialize)]
struct InspectInput {
    file: String,
    #[serde(default)]
    against: Vec<String>,
    compare_to: Option<String>,
}

#[async_trait]
impl Tool for CadInspect {
    fn name(&self) -> &str {
        "cad_inspect"
    }
    fn description(&self) -> &str {
        "Measure a finished part, exactly, from its STEP file: every hole and cylinder, where its flat faces are, and \
         as it would print with Z up (area on the bed, overhangs, thinnest walls). With `against`, also the fit to other \
         parts where they stand in the same coordinates, such as the phone a case goes around: how much they \
         overlap and where, and for each face of the other part the smallest and largest gap to this part \
         (negative where they overlap). With `compare_to`, also what differs from another version of the part. It \
         reads any STEP file, so use it too on a part you did not make. It only reads."
    }
    fn input_schema(&self) -> Value {
        json!({
            "type": "object",
            "required": ["file"],
            "properties": {
                "file": {
                    "type": "string",
                    "description": "Absolute path to the part's .step file in your project."
                },
                "against": {
                    "type": "array",
                    "items": {"type": "string"},
                    "maxItems": MAX_OTHER_FILES,
                    "description": "Absolute paths to the .step files of the things it has to fit."
                },
                "compare_to": {
                    "type": "string",
                    "description": "Absolute path to the .step file of an older or other version of this part."
                }
            },
            "additionalProperties": false
        })
    }
    fn annotations(&self) -> Option<Value> {
        Some(json!({"readOnlyHint": true}))
    }
    fn capability(&self) -> Capability {
        Capability::RunCad
    }
    async fn call(&self, ctx: &ToolContext, input: Value) -> Result<Value, ToolError> {
        let input: InspectInput = parse_input(self.name(), input)?;
        let file = step_file(ctx, &input.file).await?;
        let mut args: Vec<OsString> = vec!["inspect".into(), "--file".into(), file.into()];
        args.extend(step_files(ctx, "--against", &input.against).await?);
        if let Some(old) = &input.compare_to {
            args.extend(["--compare-to".into(), step_file(ctx, old).await?.into()]);
        }
        self.0.read(args).await
    }
}

/// Draws a finished part.
pub struct CadLook(Worker);

impl CadLook {
    pub fn new(deps: &ToolDeps) -> Self {
        Self(Worker::new(deps))
    }
}

#[derive(Deserialize)]
struct LookInput {
    file: String,
    views: Vec<String>,
    #[serde(default)]
    with: Vec<String>,
    zoom: Option<Zoom>,
}

#[derive(Deserialize, serde::Serialize)]
struct Zoom {
    at: [f64; 3],
    size: f64,
}

#[async_trait]
impl Tool for CadLook {
    fn name(&self) -> &str {
        "cad_look"
    }
    fn description(&self) -> &str {
        "Look at a finished part: a picture of its STEP file with rulers in millimetres and the hole ids (`H1`) that \
         `cad_build` and `cad_inspect` list. Use it when the shape matters and numbers do not settle it: a \
         complex or curved part, an unexpected `change`, the inside. A cut such as `y=0` shows the inside, and \
         several views come in one picture. Pass `with` to draw other parts in place (orange), such as the phone \
         in its case. For a size or a gap use `cad_inspect`; do not read it off the picture. Only you see the \
         picture, not the person."
    }
    fn input_schema(&self) -> Value {
        json!({
            "type": "object",
            "required": ["file", "views"],
            "properties": {
                "file": {
                    "type": "string",
                    "description": "Absolute path to the part's .step file in your project."
                },
                "views": views_schema("Up to four views, all in one picture."),
                "with": {
                    "type": "array",
                    "items": {"type": "string"},
                    "maxItems": MAX_OTHER_FILES,
                    "description": "Absolute paths to the .step files of other parts to draw with it."
                },
                "zoom": {
                    "type": "object",
                    "required": ["at", "size"],
                    "properties": {
                        "at": {
                            "type": "array",
                            "items": {"type": "number"},
                            "minItems": 3,
                            "maxItems": 3,
                            "description": "The point to look at: [x, y, z] in millimetres."
                        },
                        "size": {
                            "type": "number",
                            "exclusiveMinimum": 0,
                            "description": "How many millimetres around it the picture shows."
                        }
                    },
                    "additionalProperties": false,
                    "description": "Look at a detail instead of the whole part."
                }
            },
            "additionalProperties": false
        })
    }
    fn annotations(&self) -> Option<Value> {
        Some(json!({"readOnlyHint": true}))
    }
    fn capability(&self) -> Capability {
        Capability::RunCad
    }
    async fn call(&self, ctx: &ToolContext, input: Value) -> Result<Value, ToolError> {
        let input: LookInput = parse_input(self.name(), input)?;
        let file = step_file(ctx, &input.file).await?;
        let mut args: Vec<OsString> = vec!["look".into(), "--file".into(), file.into()];
        args.extend(["--views".into(), views_arg(&input.views)?]);
        args.extend(step_files(ctx, "--with", &input.with).await?);
        if let Some(zoom) = &input.zoom {
            if !(zoom.size.is_finite() && zoom.size > 0.0) {
                return Err(ToolError::InvalidInput(
                    "`zoom.size` must be more than 0 mm.".into(),
                ));
            }
            args.extend(["--zoom".into(), json!(zoom).to_string().into()]);
        }
        self.0.read(args).await
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::testkit::*;
    use physical_types::permissions::PermissionMode;
    use std::time::Instant;

    /// A stand-in worker: `/bin/sh <script> ...` runs the shell script, which prints `body`.
    fn fake_worker(dir: &Path, body: &str) -> PathBuf {
        let script = dir.join("fake_worker.sh");
        std::fs::write(&script, format!("#!/bin/sh\n{body}\n")).unwrap();
        script
    }

    fn cad_with(f: &Fixture, script: PathBuf) -> CadBuild {
        let mut deps = f.deps();
        deps.cad = CadConfig {
            python: PathBuf::from("/bin/sh"),
            script,
        };
        CadBuild::new(&deps)
    }

    fn success_json(f: &Fixture) -> String {
        json!({
            "ok": true, "name": "part", "step": f.workspace.join("part.step"), "stl": f.workspace.join("part.stl"),
            "bbox": {"min": [0, 0, 0], "max": [40, 20, 30], "size": [40, 20, 30]},
            "volume_mm3": 2400.0, "area_mm2": 3000.0, "solids": 1, "valid": true, "watertight": true,
            "triangles": 12, "solid_mass_pla_g": 2.97, "warnings": []
        })
        .to_string()
    }

    fn source(f: &Fixture) -> String {
        std::fs::write(f.workspace.join("part.py"), b"result = None\n").unwrap();
        f.workspace.join("part.py").display().to_string()
    }

    #[tokio::test]
    async fn a_good_build_returns_the_worker_report_with_a_viewer_and_stores_the_stl() {
        let f = Fixture::new();
        let script = fake_worker(
            f.dir.path(),
            &format!(
                "case \" $* \" in *\" --timeout-s 180 \"*) ;; *) echo \"missing --timeout-s 180: $*\" >&2; exit 2 ;; esac\necho 'building' >&2\ncat <<'EOF'\n{}\nEOF",
                success_json(&f)
            ),
        );
        let tool = cad_with(&f, script);
        let out = tool
            .call(
                &f.ctx(PermissionMode::Design),
                json!({"source": source(&f)}),
            )
            .await
            .unwrap();

        let sha = out["stl_sha256"].as_str().unwrap();
        assert_eq!(out["ok"], true);
        assert_eq!(out["viewer"], viewer("model", sha));
        assert_eq!(out["summary"]["size"], "40 x 20 x 30 mm");
        assert_eq!(out["summary"]["volume"], "2.4 cm3");
        assert_eq!(out["summary"]["watertight"], "yes");
        assert_eq!(out["summary"]["triangles"], 12);
        let stored = f.blobs.get(sha).await.unwrap();
        assert_eq!(
            &stored[..],
            &std::fs::read(f.workspace.join("part.stl")).unwrap()[..]
        );
    }

    #[tokio::test]
    async fn a_design_of_several_parts_has_no_stl_of_its_own_but_a_design_for_the_card() {
        let f = Fixture::new();
        let report = json!({
            "ok": true, "name": "box", "step": f.workspace.join("box.step"),
            "bbox": {"min": [0, 0, 0], "max": [40, 20, 30], "size": [40, 20, 30]}, "volume_mm3": 2400.0,
            "solid_mass_pla_g": 2.97, "warnings": ["one"], "clashes": ["lid and box overlap: 3 mm3 at (0, 0, 9)"],
            "parts": [{"name": "box", "count": 1}, {"name": "lid", "count": 1}]
        });
        let body = format!(
            "while [ $# -gt 0 ]; do [ \"$1\" = --design ] && printf '{{\"format\":\"physical-design\"}}' > \"$2\"; shift; done\ncat <<'EOF'\n{report}\nEOF"
        );
        let out = cad_with(&f, fake_worker(f.dir.path(), &body))
            .call(
                &f.ctx(PermissionMode::Design),
                json!({"source": source(&f)}),
            )
            .await
            .unwrap();
        let design = f
            .blobs
            .get(out["design_sha256"].as_str().unwrap())
            .await
            .unwrap();
        assert_eq!(&design[..], br#"{"format":"physical-design"}"#);
        assert!(out.get("stl_sha256").is_none() && out.get("viewer").is_none());
        assert_eq!(
            out["summary"],
            json!({"size": "40 x 20 x 30 mm", "volume": "2.4 cm3", "solid_mass_pla": "2.97 g (upper bound)",
                   "warnings": 1, "parts": 2, "clashes": 1})
        );
    }

    #[tokio::test]
    async fn a_failed_build_says_why_and_includes_the_traceback() {
        let f = Fixture::new();
        let failure = json!({"ok": false, "error": "ValueError: bad radius", "traceback_tail": "File \"part.py\", line 3\nValueError"});
        let script = fake_worker(
            f.dir.path(),
            &format!("cat <<'EOF'\n{failure}\nEOF\nexit 1"),
        );
        let err = cad_with(&f, script)
            .call(
                &f.ctx(PermissionMode::Design),
                json!({"source": source(&f)}),
            )
            .await
            .unwrap_err();
        assert!(
            matches!(&err, ToolError::Failed(m) if m.contains("bad radius") && m.contains("line 3") && m.contains("call `cad_build` again")),
            "{err:?}"
        );
    }

    #[tokio::test]
    async fn a_failed_build_shows_what_the_script_printed() {
        let f = Fixture::new();
        let failure = json!({"ok": false, "error": "AssertionError: slot", "traceback_tail": "", "output": "slot is 6.0"});
        let script = fake_worker(
            f.dir.path(),
            &format!("cat <<'EOF'\n{failure}\nEOF\nexit 1"),
        );
        let err = cad_with(&f, script)
            .call(
                &f.ctx(PermissionMode::Design),
                json!({"source": source(&f)}),
            )
            .await
            .unwrap_err();
        assert!(
            matches!(&err, ToolError::Failed(m) if m.contains("AssertionError: slot") && m.contains("slot is 6.0") && !m.contains("Traceback")),
            "{err:?}"
        );
    }

    /// A worker that reports the arguments it got, one per element, and a picture.
    fn echo_worker(f: &Fixture) -> crate::ToolDeps {
        let body = r#"args=""
for a in "$@"; do args="$args${args:+,}\"$(printf %s "$a" | sed 's/"/\\"/g')\""; done
printf '{"ok": true, "args": [%s], "image": {"mime_type": "image/png", "data": "AAAA"}}\n' "$args""#;
        let mut deps = f.deps();
        deps.cad = CadConfig {
            python: PathBuf::from("/bin/sh"),
            script: fake_worker(f.dir.path(), body),
        };
        deps
    }

    fn step(f: &Fixture, name: &str) -> String {
        std::fs::write(f.workspace.join(name), b"ISO-10303-21;\n").unwrap();
        let path = std::fs::canonicalize(f.workspace.join(name)).unwrap();
        path.display().to_string()
    }

    #[tokio::test]
    async fn views_reach_the_worker_and_the_picture_comes_back() {
        let f = Fixture::new();
        let (case, phone) = (step(&f, "case.step"), step(&f, "phone.STP"));
        let out = CadLook::new(&echo_worker(&f))
            .call(
                &f.ctx(PermissionMode::Design),
                json!({"file": case, "views": ["iso", "y=0"], "with": [phone], "zoom": {"at": [1, 2, 3.5], "size": 10}}),
            )
            .await
            .unwrap();
        assert_eq!(
            out["args"],
            json!([
                "look",
                "--file",
                case,
                "--views",
                "[\"iso\",\"y=0\"]",
                "--with",
                phone,
                "--zoom",
                "{\"at\":[1.0,2.0,3.5],\"size\":10.0}",
                "--timeout-s",
                "180"
            ])
        );
        assert_eq!(out["image"]["mime_type"], "image/png");
    }

    #[tokio::test]
    async fn inspect_passes_the_parts_to_fit_and_the_old_version() {
        let f = Fixture::new();
        let (case, phone, old) = (
            step(&f, "case.step"),
            step(&f, "phone.step"),
            step(&f, "old.step"),
        );
        let out = CadInspect::new(&echo_worker(&f))
            .call(
                &f.ctx(PermissionMode::Design),
                json!({"file": case, "against": [phone], "compare_to": old}),
            )
            .await
            .unwrap();
        assert_eq!(
            out["args"],
            json!([
                "inspect",
                "--file",
                case,
                "--against",
                phone,
                "--compare-to",
                old,
                "--timeout-s",
                "180"
            ])
        );
    }

    /// Each path an agent can name goes through the same check: a STEP file, inside the project.
    #[tokio::test]
    async fn reading_tools_refuse_files_outside_the_project_and_other_kinds_of_file() {
        let f = Fixture::new();
        let deps = echo_worker(&f);
        let ctx = f.ctx(PermissionMode::Design);
        let part = step(&f, "part.step");
        let outside = f.dir.path().join("outside.step");
        std::fs::write(&outside, b"").unwrap();
        std::os::unix::fs::symlink(&outside, f.workspace.join("link.step")).unwrap();
        let link = f.workspace.join("link.step").display().to_string();
        let stl = f.workspace.join("part.stl").display().to_string();
        let (look, inspect) = (CadLook::new(&deps), CadInspect::new(&deps));
        for bad in [outside.display().to_string(), link, stl] {
            let views = json!(["iso"]);
            let calls: [(&dyn Tool, Value); 5] = [
                (&look, json!({"file": bad, "views": views})),
                (&look, json!({"file": part, "views": views, "with": [bad]})),
                (&inspect, json!({"file": bad})),
                (&inspect, json!({"file": part, "against": [bad]})),
                (&inspect, json!({"file": part, "compare_to": bad})),
            ];
            for (tool, input) in calls {
                let err = tool.call(&ctx, input.clone()).await.unwrap_err();
                assert!(
                    matches!(&err, ToolError::InvalidInput(m) if m.contains("outside") || m.contains("not a STEP file")),
                    "{input}: {err:?}"
                );
            }
        }
        for views in [json!([]), json!(["iso", "x=0", "y=0", "z=0", "top"])] {
            let err = look
                .call(&ctx, json!({"file": part, "views": views}))
                .await
                .unwrap_err();
            assert!(matches!(err, ToolError::InvalidInput(m) if m.contains("1 to 4")));
        }
    }

    #[tokio::test]
    async fn a_reading_tool_passes_on_what_the_worker_says_is_wrong() {
        let f = Fixture::new();
        let failure = json!({"ok": false, "error": "unknown view 'side': use front, back"});
        let mut deps = f.deps();
        deps.cad = CadConfig {
            python: PathBuf::from("/bin/sh"),
            script: fake_worker(
                f.dir.path(),
                &format!("cat <<'EOF'\n{failure}\nEOF\nexit 1"),
            ),
        };
        let err = CadLook::new(&deps)
            .call(
                &f.ctx(PermissionMode::Design),
                json!({"file": step(&f, "part.step"), "views": ["side"]}),
            )
            .await
            .unwrap_err();
        assert!(
            matches!(&err, ToolError::Failed(m) if m == "unknown view 'side': use front, back."),
            "{err:?}"
        );
    }

    #[tokio::test]
    async fn a_worker_that_crashes_without_a_result_shows_the_end_of_its_stderr() {
        let f = Fixture::new();
        let script = fake_worker(f.dir.path(), "echo 'segfault in OCC' >&2\nexit 139");
        let err = cad_with(&f, script)
            .call(
                &f.ctx(PermissionMode::Design),
                json!({"source": source(&f)}),
            )
            .await
            .unwrap_err();
        assert!(
            matches!(&err, ToolError::Failed(m) if m.contains("segfault in OCC")),
            "{err:?}"
        );
    }

    #[tokio::test]
    async fn a_build_over_the_time_limit_is_killed_and_says_so() {
        let f = Fixture::new();
        let script = fake_worker(f.dir.path(), "sleep 30");
        let tool = cad_with(&f, script).with_timeout(Duration::from_millis(300));
        let started = Instant::now();
        let err = tool
            .call(
                &f.ctx(PermissionMode::Design),
                json!({"source": source(&f)}),
            )
            .await
            .unwrap_err();
        assert!(
            started.elapsed() < Duration::from_secs(10),
            "the child was not killed"
        );
        assert!(
            matches!(&err, ToolError::Failed(m) if m.contains("killed")),
            "{err:?}"
        );
    }

    #[tokio::test]
    async fn a_missing_worker_says_how_to_fix_it() {
        let f = Fixture::new();
        let mut deps = f.deps();
        deps.cad = CadConfig {
            python: PathBuf::from("/nonexistent/python"),
            script: PathBuf::from("/nonexistent/cad_build.py"),
        };
        let err = CadBuild::new(&deps)
            .call(
                &f.ctx(PermissionMode::Design),
                json!({"source": source(&f)}),
            )
            .await
            .unwrap_err();
        assert!(
            matches!(&err, ToolError::Failed(m) if m.contains("setup.sh")),
            "{err:?}"
        );
    }

    #[tokio::test]
    async fn rejects_sources_that_are_not_python_files_in_the_project() {
        let f = Fixture::new();
        let tool = cad_with(&f, fake_worker(f.dir.path(), "exit 0"));
        let ctx = f.ctx(PermissionMode::Design);
        let not_py = f.workspace.join("part.stl").display().to_string();
        assert!(matches!(
            tool.call(&ctx, json!({"source": not_py})).await,
            Err(ToolError::InvalidInput(m)) if m.contains(".py")
        ));
        let relative = tool
            .call(&ctx, json!({"source": "part.py"}))
            .await
            .unwrap_err();
        assert!(matches!(relative, ToolError::InvalidInput(m) if m.contains("ABSOLUTE")));
        let outside = f.dir.path().join("evil.py");
        std::fs::write(&outside, b"").unwrap();
        let err = tool
            .call(&ctx, json!({"source": outside.display().to_string()}))
            .await
            .unwrap_err();
        assert!(matches!(err, ToolError::InvalidInput(m) if m.contains("outside")));
        let bad_name = tool
            .call(&ctx, json!({"source": source(&f), "name": "../x"}))
            .await
            .unwrap_err();
        assert!(matches!(bad_name, ToolError::InvalidInput(_)));
    }

    #[test]
    fn the_stderr_tail_keeps_only_the_end() {
        let long: Vec<u8> = (0..10_000u32).map(|i| b'a' + (i % 26) as u8).collect();
        let t = tail(&long, STDERR_TAIL_BYTES);
        assert_eq!(t.len(), STDERR_TAIL_BYTES);
        assert!(long.ends_with(t.as_bytes()));
    }

    #[test]
    fn numbers_read_well_in_the_summary() {
        assert_eq!(num(40.0), "40");
        assert_eq!(num(2.5), "2.5");
        assert_eq!(num(2.971), "2.97");
        assert_eq!(num(0.0), "0");
    }
}
