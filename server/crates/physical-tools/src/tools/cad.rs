//! CAD tool: build a build123d part from the agent's project through the CAD worker.
//!
//! The worker is a child process (`workers/cad`), started with `kill_on_drop` and a hard time limit. It writes the
//! `.step` and `.stl` next to the source and prints one JSON line. The STL is kept in the blob store, so the viewer
//! and the print request can refer to it by hash.

use super::{ToolDeps, failed, parse_input, viewer};
use crate::workspace;
use crate::{Tool, ToolContext, ToolError};
use async_trait::async_trait;
use bytes::Bytes;
use physical_store::BlobStore;
use physical_types::permissions::Capability;
use serde::Deserialize;
use serde_json::{Value, json};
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

/// Hard limit for one build, from start to exit. The worker's own `--timeout-s` is checked between steps only.
pub const BUILD_TIMEOUT: Duration = Duration::from_secs(180);
/// How much of the worker's stderr is kept for an error message.
const STDERR_TAIL_BYTES: usize = 4096;

pub struct CadBuild {
    blobs: Arc<dyn BlobStore>,
    cad: CadConfig,
    timeout: Duration,
}

impl CadBuild {
    pub fn new(deps: &ToolDeps) -> Self {
        Self {
            blobs: deps.blobs.clone(),
            cad: deps.cad.clone(),
            timeout: BUILD_TIMEOUT,
        }
    }

    #[cfg(test)]
    pub(crate) fn with_timeout(mut self, timeout: Duration) -> Self {
        self.timeout = timeout;
        self
    }
}

#[derive(Deserialize)]
struct CadInput {
    source: String,
    name: Option<String>,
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

/// The flat summary the viewer shows: label to string or number.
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
    json!({
        "size": size,
        "volume": format!("{} cm3", num(v["volume_mm3"].as_f64().unwrap_or(0.0) / 1000.0)),
        "solid_mass_pla": format!("{} g (upper bound)", num(v["solid_mass_pla_g"].as_f64().unwrap_or(0.0))),
        "triangles": v["triangles"].clone(),
        "solids": v["solids"].clone(),
        "watertight": yes_no("watertight"),
        "valid": yes_no("valid"),
        "warnings": v["warnings"].as_array().map(Vec::len).unwrap_or(0),
    })
}

/// The worker's JSON line: the last non-empty line of its stdout.
fn last_json_line(stdout: &str) -> Option<Value> {
    let line = stdout.lines().rev().find(|l| !l.trim().is_empty())?;
    serde_json::from_str(line.trim()).ok()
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
        "Build a 3D part from a build123d Python file in your project. Use it after every change to the source, \
         and read the `warnings`. The source is an absolute path to a `.py` file in your project, such as \
         `/home/me/Repos/bracket/cad/bracket/bracket.py`; the script must assign the finished shape to `result` \
         (or define a single Part, Compound or Solid at module level). Dimensions are in millimetres. On success \
         the `.step` and `.stl` are written next to the source (named after the file, or `name` if given), and the \
         result gives the bounding box, volume, surface area, solid count, `valid` and `watertight` flags, \
         triangle count, an upper bound of the solid's PLA mass, `warnings` (invalid shape, not watertight, more \
         than one solid, a side over the 256 mm bed, a side under 0.4 mm), a `summary`, and a `viewer` so the \
         person can see the model. On failure the error includes the Python traceback: fix the script and build \
         again. A build is stopped after 180 seconds."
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
                }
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

        let mut cmd = tokio::process::Command::new(&self.cad.python);
        cmd.arg(&self.cad.script)
            .arg("--source")
            .arg(&source)
            .arg("--out-dir")
            .arg(out_dir)
            .arg("--timeout-s")
            .arg(self.timeout.as_secs().max(1).to_string());
        if let Some(name) = &input.name {
            cmd.arg("--name").arg(name);
        }
        cmd.stdin(Stdio::null())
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
                    "The CAD build ran longer than {} s and was killed. Check the source for a very slow \
                     operation (a large fillet or boolean on many faces, a huge loop) and simplify it.",
                    self.timeout.as_secs()
                )));
            }
            Ok(Err(e)) => return Err(failed("The CAD worker failed while running", e)),
            Ok(Ok(out)) => out,
        };

        let stdout = String::from_utf8_lossy(&output.stdout);
        let stderr_tail = tail(&output.stderr, STDERR_TAIL_BYTES);
        let Some(report) = last_json_line(&stdout) else {
            return Err(ToolError::Failed(format!(
                "The CAD worker did not report a result (exit status {}). Its stderr ends with:\n{stderr_tail}",
                output.status
            )));
        };

        let ok = output.status.success() && report["ok"] == json!(true);
        if !ok {
            let error = report["error"].as_str().unwrap_or("unknown error");
            let traceback = report["traceback_tail"].as_str().unwrap_or("");
            let mut msg = format!("The part did not build: {error}.");
            if !traceback.trim().is_empty() {
                msg.push_str(&format!("\nTraceback (end):\n{traceback}"));
            }
            msg.push_str(" Fix the source and call `cad_build` again.");
            return Err(ToolError::Failed(msg));
        }

        let stl_path = report["stl"].as_str().map(PathBuf::from).ok_or_else(|| {
            ToolError::Failed("The CAD worker reported success without an STL file.".into())
        })?;
        let stl = tokio::fs::read(&stl_path)
            .await
            .map_err(|e| ToolError::Failed(format!("The CAD worker wrote no readable STL: {e}")))?;
        let stem = report["name"].as_str().unwrap_or("part").to_string();
        let blob = self
            .blobs
            .put(
                Bytes::from(stl),
                Some(format!("{stem}.stl")),
                Some("model/stl".into()),
            )
            .await
            .map_err(|e| failed("Could not store the STL", e))?;

        let mut out = report.clone();
        out["stl_sha256"] = json!(blob.sha256);
        out["viewer"] = viewer("model", &blob.sha256);
        out["summary"] = summary(&report);
        Ok(out)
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
