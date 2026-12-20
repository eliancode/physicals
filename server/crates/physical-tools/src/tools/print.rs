//! Print tools: see the queue, and file a print request into it.
//!
//! Filing a request is the agent's usual end of the road: the request waits in the queue for a person to start it. Starting
//! a print is a different tool (`start_print`, in `manage.rs`), which needs its own capability.

use super::manage::{needs_thread, place_of, set_callback, thread_id};
use super::{
    ToolDeps, blob_view, failed, is_sha256, parse_input, stringify_map, viewer, viewer_meta,
};
use crate::queue::{request_view, snapshot};
use crate::workspace;
use crate::{Tool, ToolContext, ToolError};
use async_trait::async_trait;
use base64::Engine;
use base64::engine::general_purpose::STANDARD;
use bytes::Bytes;
use physical_device::DeviceLookup;
use physical_printing::{NewPrintRequest, PrintError, PrintService};
use physical_store::BlobStore;
use physical_types::permissions::{Capability, Decision};
use physical_types::printing::{MAX_FILE_NAME, PrintRequestState, check_file_name};
use physical_types::{BlobRef, DeviceId, PrintRequestId, SpoolId};
use serde::Deserialize;
use serde_json::{Value, json};
use std::collections::BTreeMap;
use std::path::{Path, PathBuf};
use std::sync::Arc;

const MAX_TITLE: usize = 120;
const MAX_NOTE: usize = 4000;

fn state_hint(s: PrintRequestState) -> &'static str {
    use PrintRequestState::*;
    match s {
        Drafted => "still being assembled",
        Queued => "in the queue, waiting for a person to say the bed is clear",
        Armed => "a person started it; it is being sent to the printer",
        Running => "printing now",
        Done => "finished printing",
        Failed => "the print failed",
        Declined => {
            "a person declined it; see the reason and do not refile the same thing unchanged"
        }
        Cancelled => "cancelled",
        Expired => "nobody answered in time",
    }
}

pub struct QueueStatus {
    printing: Arc<dyn PrintService>,
    devices: Arc<dyn DeviceLookup>,
}

impl QueueStatus {
    pub(super) fn new(deps: &ToolDeps) -> Self {
        Self {
            printing: deps.printing.clone(),
            devices: deps.devices.clone(),
        }
    }
}

#[derive(Deserialize)]
struct QueueInput {
    request_id: Option<String>,
}

#[async_trait]
impl Tool for QueueStatus {
    fn name(&self) -> &str {
        "queue_status"
    }
    fn description(&self) -> &str {
        "Show the shared print queue. Read-only. Returns `queue` (every print that waits, in the order \
         they will print; `position` is per printer, 1 = next; `scheduled_for` marks a confirmed later start, \
         `on_printer` that its file `printer_file` \
         can be started on the printer's screen), `printing`, `printers` and `now` (this machine's time, for `not_before`). Only you see \
         it: when the person asks to see the queue, call `show_card`. Pass a \
         `request_id` (from `file_print_request`) to also get that one request's current `state` and what it \
         means. States: queued, armed, running, done, failed, cancelled (older requests may also be \
         declined or expired). Use it to check what happened to something you asked for, or to \
         see how busy the printers are before filing another request. To act on a request, use `reorder_queue`, `remove_from_queue`, `start_print`, `unschedule_print` or `cancel_print`."
    }
    fn input_schema(&self) -> Value {
        json!({
            "type": "object",
            "properties": {
                "request_id": {
                    "type": "string",
                    "description": "Optional: the `request_id` that `file_print_request` returned, to see that request's state."
                }
            },
            "additionalProperties": false
        })
    }
    fn capability(&self) -> Capability {
        Capability::ReadDevices
    }
    fn annotations(&self) -> Option<Value> {
        Some(json!({"readOnlyHint": true}))
    }
    async fn call(&self, _ctx: &ToolContext, input: Value) -> Result<Value, ToolError> {
        let input: QueueInput = parse_input(self.name(), input)?;
        let mut out = snapshot(self.printing.as_ref(), self.devices.as_ref())
            .await
            .map_err(|e| failed("Could not read the queue", e))?;
        out["viewer"] = json!({"kind": "queue"});
        if let Some(id) = input.request_id.filter(|s| !s.trim().is_empty()) {
            let id = PrintRequestId::from(id.trim());
            let r = self.printing.get(&id).await.map_err(|e| match e {
                PrintError::NotFound(_) => ToolError::InvalidInput(format!(
                    "There is no print request `{id}`. Use the `request_id` that `file_print_request` returned."
                )),
                other => failed("Could not read the request", other),
            })?;
            let mut v = request_view(&r);
            v["meaning"] = json!(state_hint(r.state));
            out["request"] = v;
        }
        Ok(out)
    }
}

pub struct FilePrintRequest {
    pictures_dir: PathBuf,
    printing: Arc<dyn PrintService>,
    blobs: Arc<dyn BlobStore>,
    callbacks: Option<Arc<dyn crate::PrintCallbacks>>,
    devices: Arc<dyn DeviceLookup>,
}

impl FilePrintRequest {
    pub(super) fn new(deps: &ToolDeps) -> Self {
        Self {
            pictures_dir: deps.pictures_dir.clone(),
            printing: deps.printing.clone(),
            blobs: deps.blobs.clone(),
            callbacks: deps.callbacks.clone(),
            devices: deps.devices.clone(),
        }
    }

    async fn blob_from_sha(
        &self,
        sha: &str,
        name: String,
        media_type: &str,
    ) -> Result<BlobRef, ToolError> {
        let sha = sha.trim().to_ascii_lowercase();
        if !is_sha256(&sha) {
            return Err(ToolError::InvalidInput(format!(
                "`{sha}` is not a SHA-256 (64 hex characters). Use the `gcode.sha256` from `slice_model`."
            )));
        }
        let data = self.blobs.get(&sha).await.map_err(|_| {
            ToolError::InvalidInput(format!(
                "No stored file has the SHA-256 `{sha}`. Use the value `slice_model` returned, or give \
                 `gcode_path` instead."
            ))
        })?;
        Ok(BlobRef {
            sha256: sha,
            size: data.len() as u64,
            name: Some(name),
            media_type: Some(media_type.to_string()),
        })
    }

    async fn blob_from_path(
        &self,
        ctx: &ToolContext,
        path: &str,
        media_type: &str,
    ) -> Result<BlobRef, ToolError> {
        let resolved = workspace::resolve_existing(&ctx.roots, path).await?;
        let data = workspace::read_file(&resolved).await?;
        let name = resolved
            .file_name()
            .and_then(|n| n.to_str())
            .unwrap_or("file")
            .to_string();
        self.blobs
            .put(Bytes::from(data), Some(name), Some(media_type.to_string()))
            .await
            .map_err(|e| failed("Could not store the file", e))
    }
}

#[derive(Deserialize)]
struct FileInput {
    device_id: String,
    title: String,
    file_name: String,
    note: String,
    material: String,
    preset_family: String,
    gcode_sha256: Option<String>,
    gcode_path: Option<String>,
    model_sha256: Option<String>,
    model_path: Option<String>,
    #[serde(default)]
    settings: BTreeMap<String, Value>,
    spool_id: Option<String>,
    notify_thread_id: Option<String>,
    #[serde(default)]
    time_lapse: bool,
}

/// `1 h 5 min`, or `12 min` under an hour.
pub(super) fn print_time(seconds: u32) -> String {
    let (h, m) = (seconds / 3600, (seconds % 3600) / 60);
    if h > 0 {
        format!("{h} h {m} min")
    } else {
        format!("{m} min")
    }
}

#[async_trait]
impl Tool for FilePrintRequest {
    fn name(&self) -> &str {
        "file_print_request"
    }
    fn description(&self) -> &str {
        "Add a print to the shared print queue. It does NOT start the print. It shows the person one card \
         with the 3D layers, weight, time, the G-code checks and buttons to print it or remove it (cards show in Claude \
         and Codex threads; in any other agent show the result's `picture` yourself). It works while \
         another print runs: the new one goes to the end of the queue. The print starts only after a person has checked the bed is clear and the right filament \
         is loaded. File once, when the design is ready: every call adds another card to the chat. If you have \
         to change a filed print, `remove_from_queue` the old one first. \
         Before calling this, slice the model with \
         `slice_model` and use its result. Give: `device_id` (from `list_devices`), a short `title`, a clean `file_name` (the person reads it on the \
         printer's screen), a \
         `note` that tells the person what the print is for and anything they should know or check (for \
         example 'test fit of the bracket, PETG spool must be loaded'), `material`, `preset_family`, and the \
         sliced file as exactly one of `gcode_sha256` (from `slice_model`) or `gcode_path` (the absolute path \
         of the .gcode file in your project). Give `notify_thread_id` (your thread id), so you are told when it moves in the queue and how it ends. Optionally add `model_sha256` or `model_path` (absolute path) so \
         the person gets a 3D preview of the model, `settings` (the key slicer settings you chose, as name to \
         value, shown to the person), and `spool_id` (from `list_filament`) for the spool you expect. Set `time_lapse` only when the person asked for a video of this print. The server \
         reads the G-code itself and refuses to file a request whose file fails its safety checks; the error \
         says what to fix. File one request per distinct print; do not file duplicates. The result has the \
         `request_id`, a `summary`, the `checks`, a `viewer` and a `picture` of the part (a PNG file). After filing, stop and tell the person it is \
         in the queue and what to check. Call `start_print` only when the person asks you to print it."
    }
    fn input_schema(&self) -> Value {
        json!({
            "type": "object",
            "required": ["device_id", "title", "file_name", "note", "material", "preset_family", "notify_thread_id"],
            "properties": {
                "device_id": {"type": "string", "description": "The printer's id from `list_devices`."},
                "title": {"type": "string", "description": "Short name of the print, shown in the queue. At most 120 characters."},
                "file_name": {"type": "string", "maxLength": MAX_FILE_NAME, "pattern": "^[a-z0-9]+(-[a-z0-9]+)*$", "description": "What the file is called on the printer's screen, such as `a8-front` or `phone-stand`: the part, in as few words as tell it apart. Lowercase words and digits joined by hyphens, no extension, at most 32 characters. Settings, reasons, sizes and 'reprint' belong in `title` or `note`. If the name is already in use the server adds -2, -3, and so on."},
                "note": {"type": "string", "description": "What the print is for and what the person should know or check. Plain sentences."},
                "material": {"type": "string", "description": "Filament material the G-code was sliced for, e.g. `PLA`."},
                "preset_family": {"type": "string", "description": "Slicer preset family used, e.g. `elegoo-cc2`."},
                "gcode_sha256": {"type": "string", "description": "SHA-256 of the sliced G-code, from the `slice_model` result. Give this OR `gcode_path`."},
                "gcode_path": {"type": "string", "description": "Absolute path to a .gcode file in your project, e.g. `/home/me/Repos/bracket/bracket.gcode`. Give this OR `gcode_sha256`."},
                "model_sha256": {"type": "string", "description": "Optional: SHA-256 of the model, from `slice_model`, for the 3D preview."},
                "model_path": {"type": "string", "description": "Optional: absolute path to the STL or 3MF file in your project, for the 3D preview. Use instead of `model_sha256`."},
                "settings": {
                    "type": "object",
                    "description": "Optional: the key slicer settings you chose, as name to value (quality, supports, infill...). Shown to the person.",
                    "additionalProperties": {"type": ["string", "number", "boolean"]}
                },
                "spool_id": {"type": "string", "description": "Optional: id of the filament spool you expect, from `list_filament`."},
                "notify_thread_id": {"type": "string", "description": "The id of the thread you run in (`echo $T3CODE_THREAD_ID`). The server messages it when the print moves in the queue or ends (done, failed or cancelled)."},
                "time_lapse": {"type": "boolean", "description": "Record a time-lapse with the printer's camera. Only when the person asked for one; never suggest it was recorded otherwise. Needs a printer with `can_record_time_lapse` in `list_devices`. After the print, `export_time_lapse` saves the video. Default false."}
            }
        })
    }
    fn capability(&self) -> Capability {
        Capability::RequestPrint
    }
    fn meta(&self) -> Option<Value> {
        Some(viewer_meta())
    }
    async fn call(&self, ctx: &ToolContext, input: Value) -> Result<Value, ToolError> {
        let input: FileInput = parse_input(self.name(), input)?;
        let thread = thread_id(input.notify_thread_id.as_deref())?;
        if thread.is_none() {
            return Err(needs_thread());
        }

        let title = input.title.trim().to_string();
        let note = input.note.trim().to_string();
        if title.is_empty() || title.chars().count() > MAX_TITLE {
            return Err(ToolError::InvalidInput(format!(
                "`title` must be 1 to {MAX_TITLE} characters."
            )));
        }
        if note.is_empty() || note.chars().count() > MAX_NOTE {
            return Err(ToolError::InvalidInput(format!(
                "`note` must say what the print is for (1 to {MAX_NOTE} characters)."
            )));
        }
        let file_name = input.file_name.trim().to_string();
        check_file_name(&file_name).map_err(|why| {
            ToolError::InvalidInput(format!(
                "`file_name` \"{file_name}\" is not a clean name for the printer's screen: {why}. Name the part, \
                 such as `a8-front` or `phone-stand`."
            ))
        })?;
        let device_id = DeviceId::from(input.device_id.trim());
        let Some(device) = self.devices.get(&device_id) else {
            let known: Vec<String> = self
                .devices
                .list()
                .iter()
                .map(|d| d.info().id.to_string())
                .collect();
            return Err(ToolError::InvalidInput(format!(
                "There is no printer with id `{device_id}`. Known printers: {}. Call `list_devices`.",
                if known.is_empty() {
                    "none".into()
                } else {
                    known.join(", ")
                }
            )));
        };
        if input.time_lapse && ctx.permissions.decide(Capability::Camera) != Decision::Allow {
            return Err(ToolError::Denied(
                "`time_lapse` records with the printer's camera, which needs the `camera` capability. The person \
                 can add it to `extra` in the server's config. Nothing was filed; leave `time_lapse` out to file \
                 the print without a video."
                    .into(),
            ));
        }
        let profile = device.profile().clone();
        let printer_name = device.info().name.clone();

        let name = format!("{}.gcode", file_name);
        let gcode = match (&input.gcode_sha256, &input.gcode_path) {
            (Some(sha), None) => self.blob_from_sha(sha, name, "text/x.gcode").await?,
            (None, Some(path)) => self.blob_from_path(ctx, path, "text/x.gcode").await?,
            _ => {
                return Err(ToolError::InvalidInput(
                    "Give the sliced file as exactly one of `gcode_sha256` or `gcode_path`.".into(),
                ));
            }
        };
        let model = match (&input.model_sha256, &input.model_path) {
            (Some(sha), None) => Some(
                self.blob_from_sha(sha, format!("{}.stl", file_name), "model/stl")
                    .await?,
            ),
            (None, Some(path)) => {
                let media = if path.to_ascii_lowercase().ends_with(".3mf") {
                    "model/3mf"
                } else {
                    "model/stl"
                };
                Some(self.blob_from_path(ctx, path, media).await?)
            }
            (None, None) => None,
            _ => {
                return Err(ToolError::InvalidInput(
                    "Give the model as at most one of `model_sha256` or `model_path`.".into(),
                ));
            }
        };
        let settings = stringify_map("settings", input.settings)?;

        let req = self
            .printing
            .file_request(NewPrintRequest {
                device_id,
                title,
                file_name,
                note,
                model,
                gcode: gcode.clone(),
                material: input.material.trim().to_string(),
                preset_family: input.preset_family.trim().to_string(),
                settings,
                spool_id: input.spool_id.filter(|s| !s.trim().is_empty()).map(|s| SpoolId::from(s.trim())),
                time_lapse: input.time_lapse,
            })
            .await
            .map_err(|e| match e {
                PrintError::Refused(why) => ToolError::Failed(format!(
                    "The request was refused and NOT filed: {why}. Fix the problem (re-slice or change the \
                     settings if the G-code is at fault) and file again."
                )),
                PrintError::NotFound(what) => ToolError::InvalidInput(format!("Not found: {what}.")),
                PrintError::Other(msg) => ToolError::Failed(format!("Could not file the request: {msg}")),
            })?;

        let callback = set_callback(&self.callbacks, &req.id, &thread);

        // The G-code checks the person sees. The server's own analysis, run again on the stored file so the \
        // result shows the checks in full (the request keeps only its summary).
        let bytes = self
            .blobs
            .get(&req.gcode.sha256)
            .await
            .map_err(|e| failed("Could not read the filed G-code back", e))?;
        let picture = save_picture(&self.pictures_dir, &req.gcode.sha256, &bytes).await;
        let material = req.summary.material.clone();
        let report = tokio::task::spawn_blocking(move || {
            physical_gcode::analyze(&String::from_utf8_lossy(&bytes), &profile, &material)
        })
        .await
        .map_err(|e| failed("G-code analysis did not finish", e))?;
        let checks: Vec<Value> = report
            .checks
            .iter()
            .map(|c| json!({"name": c.name, "ok": c.ok, "detail": c.detail}))
            .collect();

        Ok(json!({
            "ok": true,
            "request_id": req.id,
            "state": req.state,
            "position": place_of(self.printing.as_ref(), &req.id).await.ok().flatten(),
            "title": req.title,
            "printer_file": req.printer_file(),
            "device_id": req.device_id,
            "gcode": blob_view(&req.gcode),
            "summary": {
                "weight_g": round2(req.summary.weight_g as f64),
                "print_time": print_time(req.summary.time_s),
                "material": req.summary.material,
                "preset": req.summary.preset_family,
                "layer_height_mm": round2(report.layer_height_mm as f64),
                "printer": printer_name,
                "request_id": req.id,
                "state": req.state,
            },
            "settings": req.summary.settings,
            "time_lapse": req.time_lapse,
            "checks": checks,
            "viewer": viewer("gcode", &req.gcode.sha256),
            "picture": picture,
            "callback": callback,
            "message": "The print is in the queue. Nothing has been printed. It starts once a person says the bed \
                        is clear: to you, with the button on its card or in the desktop notification, or by \
                        starting `printer_file` on the printer's screen. Say briefly what to check and stop \
                        there. Call `start_print` only if the person asks you to print it. Use \
                        `queue_status` with this `request_id` later to see what happened to it. The card shows only in \
                        Claude and Codex threads. If you are another agent (Devin, or any agent T3 Code runs over ACP), \
                        the person sees NO card and no layer view: embed `picture` as a Markdown image, give the time \
                        and weight, and do not point at a preview or at buttons.",
        }))
    }
}

/// The biggest picture inside the G-code, as a PNG.
fn embedded_picture(gcode: &[u8]) -> Option<Vec<u8>> {
    // The pictures are near the start; a long print is tens of megabytes.
    let head = String::from_utf8_lossy(&gcode[..gcode.len().min(1024 * 1024)]);
    head.split("; thumbnail begin ")
        .skip(1)
        .filter_map(|block| {
            let (body, _) = block.split_once("; thumbnail end")?;
            let data: String = body
                .lines()
                .skip(1)
                .map(|l| l.trim_start_matches(';').trim())
                .collect();
            STANDARD.decode(data).ok()
        })
        .filter(|png| png.starts_with(b"\x89PNG"))
        .max_by_key(Vec::len)
}

/// Write the G-code's picture where an agent can embed it from. `None` when there is none; the print is filed either
/// way, so a failed write is only logged.
async fn save_picture(dir: &Path, sha256: &str, gcode: &[u8]) -> Option<String> {
    let png = embedded_picture(gcode)?;
    let file = dir.join(format!("{sha256}.png"));
    let written = async {
        tokio::fs::create_dir_all(dir).await?;
        tokio::fs::write(&file, png).await
    }
    .await;
    match written {
        Ok(()) => Some(file.display().to_string()),
        Err(e) => {
            tracing::warn!("could not write the picture {}: {e}", file.display());
            None
        }
    }
}

/// Two decimals, for numbers a person reads in the summary.
pub(super) fn round2(v: f64) -> f64 {
    (v * 100.0).round() / 100.0
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::testkit::*;
    use physical_types::permissions::PermissionMode;

    fn tools(f: &Fixture) -> (FilePrintRequest, QueueStatus) {
        (
            FilePrintRequest::new(&f.deps()),
            QueueStatus::new(&f.deps()),
        )
    }

    fn base(f: &Fixture) -> Value {
        json!({"device_id": "dev_one", "title": "Bracket v2", "file_name": "bracket", "note": "Test fit; PETG please",
               "material": "PETG", "preset_family": "elegoo-cc2", "notify_thread_id": "thread-1",
               "gcode_path": f.workspace.join("part.gcode").display().to_string(),
               "model_path": f.workspace.join("part.stl").display().to_string(),
               "settings": {"quality": "standard", "infill": 20}})
    }

    #[tokio::test]
    async fn the_picture_in_the_gcode_is_saved_for_agents_without_cards() {
        let f = Fixture::new();
        let dir = f.dir.path().join("pictures");
        let png =
            b"\x89PNG a picture long enough to be wrapped over several comment lines".to_vec();
        let small = STANDARD.encode(b"\x89PNG small");
        let data = STANDARD.encode(&png);
        let (a, b) = data.split_at(40);
        let gcode = format!(
            "; thumbnail begin 16x16 1\n; {small}\n; thumbnail end\n; thumbnail begin 144x144 2\n; {a}\n; {b}\n; thumbnail end\nG28\n"
        );
        let path = save_picture(&dir, "abc", gcode.as_bytes()).await.unwrap();
        assert_eq!(std::fs::read(path).unwrap(), png);
        for none in [
            "G28\n",
            "; thumbnail begin 1x1 4\n; %%%%\n; thumbnail end\n",
        ] {
            assert_eq!(save_picture(&dir, "abc", none.as_bytes()).await, None);
        }
        let (file, _) = tools(&f);
        let out = file
            .call(&f.ctx(PermissionMode::Plan), base(&f))
            .await
            .unwrap();
        assert!(out["picture"].is_null(), "this G-code has no picture");
        assert!(out["message"].as_str().unwrap().contains("NO card"));
    }

    #[tokio::test]
    async fn a_time_lapse_is_off_by_default_and_needs_the_camera_capability() {
        let f = Fixture::new();
        let (file, queue) = tools(&f);
        let mut ctx = f.ctx(PermissionMode::Plan);
        let out = file.call(&ctx, base(&f)).await.unwrap();
        assert_eq!(out["time_lapse"], false);
        let mut input = base(&f);
        input["time_lapse"] = json!(true);
        let denied = file.call(&ctx, input.clone()).await.unwrap_err();
        assert!(matches!(denied, ToolError::Denied(_)), "{denied:?}");
        assert_eq!(f.printing.filed.lock().unwrap().len(), 1);
        ctx.permissions.extra.insert(Capability::Camera);
        let out = file.call(&ctx, input).await.unwrap();
        assert_eq!(out["time_lapse"], true);
        let queued = queue.call(&ctx, json!({})).await.unwrap();
        assert_eq!(queued["queue"][1]["time_lapse"], true);
    }

    #[tokio::test]
    async fn files_a_request_into_the_queue_and_starts_nothing() {
        let f = Fixture::new();
        let (file, queue) = tools(&f);
        let ctx = f.ctx(PermissionMode::Plan);
        let out = file.call(&ctx, base(&f)).await.unwrap();
        assert_eq!(out["state"], "queued");
        assert!(
            out["message"]
                .as_str()
                .unwrap()
                .contains("Nothing has been printed")
        );
        assert!(out["message"].as_str().unwrap().contains("start_print"));
        let sha = out["gcode"]["sha256"].as_str().unwrap();
        assert_eq!(out["viewer"], viewer("gcode", sha));
        assert_eq!(out["summary"]["printer"], "Printer dev_one");
        assert_eq!(out["printer_file"], "bracket.gcode");
        assert_eq!(out["summary"]["preset"], "elegoo-cc2");
        assert_eq!(out["summary"]["print_time"], "1 h 0 min");
        assert_eq!(out["summary"]["state"], "queued");
        assert!(
            out["checks"]
                .as_array()
                .unwrap()
                .iter()
                .all(|c| c["name"].is_string() && c["ok"].is_boolean())
        );

        let filed = f.printing.filed.lock().unwrap().clone();
        assert_eq!(filed.len(), 1);
        assert_eq!(filed[0].settings["infill"], "20");
        assert!(filed[0].model.is_some());
        assert!(f.blobs.exists(&filed[0].gcode.sha256).await.unwrap());
        assert!(
            f.printing.called().is_empty(),
            "filing never calls the person side"
        );

        let q = queue.call(&ctx, json!({})).await.unwrap();
        assert_eq!(q["queue"].as_array().unwrap().len(), 1);
        assert!(q.get("request").is_none());
    }

    #[test]
    fn print_time_reads_in_hours_and_minutes() {
        assert_eq!(print_time(3600), "1 h 0 min");
        assert_eq!(print_time(3725), "1 h 2 min");
        assert_eq!(print_time(720), "12 min");
    }

    #[tokio::test]
    async fn queue_status_follows_a_request_by_id_after_it_leaves_the_lists() {
        let f = Fixture::new();
        let (file, queue) = tools(&f);
        let ctx = f.ctx(PermissionMode::Plan);
        let out = file.call(&ctx, base(&f)).await.unwrap();
        let id = out["request_id"].as_str().unwrap().to_string();
        f.printing.set_state(
            &PrintRequestId::from(id.as_str()),
            PrintRequestState::Cancelled,
        );
        let q = queue.call(&ctx, json!({"request_id": id})).await.unwrap();
        assert_eq!(q["request"]["state"], "cancelled");
        assert!(q["queue"].as_array().unwrap().is_empty());

        let err = queue
            .call(&ctx, json!({"request_id": "preq_nope"}))
            .await
            .unwrap_err();
        assert!(matches!(err, ToolError::InvalidInput(m) if m.contains("preq_nope")));
    }

    #[tokio::test]
    async fn accepts_a_blob_sha_from_slice_model() {
        let f = Fixture::new();
        let (file, _) = tools(&f);
        let blob = f
            .blobs
            .put(Bytes::from_static(b"G28\n"), None, None)
            .await
            .unwrap();
        let mut input = base(&f);
        input.as_object_mut().unwrap().remove("gcode_path");
        input["gcode_sha256"] = json!(blob.sha256);
        file.call(&f.ctx(PermissionMode::Plan), input)
            .await
            .unwrap();
        assert_eq!(
            f.printing.filed.lock().unwrap()[0].gcode.sha256,
            blob.sha256
        );
    }

    #[tokio::test]
    async fn rejects_bad_inputs_without_filing() {
        let f = Fixture::new();
        let (file, _) = tools(&f);
        let ctx = f.ctx(PermissionMode::Plan);
        let mut cases = vec![];
        let mut both = base(&f);
        both["gcode_sha256"] = json!("a".repeat(64));
        cases.push(both);
        let mut neither = base(&f);
        neither.as_object_mut().unwrap().remove("gcode_path");
        cases.push(neither);
        let mut bad_sha = base(&f);
        bad_sha.as_object_mut().unwrap().remove("gcode_path");
        bad_sha["gcode_sha256"] = json!("../../etc/passwd");
        cases.push(bad_sha);
        let mut missing_sha = base(&f);
        missing_sha.as_object_mut().unwrap().remove("gcode_path");
        missing_sha["gcode_sha256"] = json!("b".repeat(64));
        cases.push(missing_sha);
        let mut relative = base(&f);
        relative["gcode_path"] = json!("part.gcode");
        cases.push(relative);
        let mut escape = base(&f);
        escape["gcode_path"] = json!(format!("{}/../part.gcode", f.workspace.display()));
        cases.push(escape);
        let mut device = base(&f);
        device["device_id"] = json!("dev_nope");
        cases.push(device);
        let mut long = base(&f);
        long["file_name"] = json!("Bracket v2, standard settings (reprint)");
        cases.push(long);
        let mut unnamed = base(&f);
        unnamed.as_object_mut().unwrap().remove("file_name");
        cases.push(unnamed);
        let mut threadless = base(&f);
        threadless
            .as_object_mut()
            .unwrap()
            .remove("notify_thread_id");
        cases.push(threadless);
        let mut note = base(&f);
        note["note"] = json!("   ");
        cases.push(note);
        for c in cases {
            let err = file.call(&ctx, c.clone()).await.unwrap_err();
            assert!(matches!(err, ToolError::InvalidInput(_)), "{c}: {err:?}");
        }
        assert!(f.printing.filed.lock().unwrap().is_empty());
    }

    #[tokio::test]
    async fn a_refused_request_explains_and_is_not_filed() {
        let f = Fixture::new();
        let (file, queue) = tools(&f);
        *f.printing.refuse_with.lock().unwrap() = Some("first layer is in the air".into());
        let ctx = f.ctx(PermissionMode::Plan);
        let err = file.call(&ctx, base(&f)).await.unwrap_err();
        assert!(
            matches!(err, ToolError::Failed(m) if m.contains("first layer") && m.contains("NOT filed"))
        );
        let q = queue.call(&ctx, json!({})).await.unwrap();
        assert!(q["queue"].as_array().unwrap().is_empty());
    }
}
