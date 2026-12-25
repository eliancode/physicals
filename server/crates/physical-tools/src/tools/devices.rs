//! Read-only device tools: printers, their live status, and filament.

use super::{ToolDeps, failed, parse_input};
use crate::{Tool, ToolContext, ToolError};
use async_trait::async_trait;
use base64::Engine;
use futures::future::join_all;
use physical_device::{DeviceLookup, PrinterDevice};
use physical_printing::PrintService;
use physical_types::DeviceId;
use physical_types::filament::Spool;
use physical_types::permissions::Capability;
use serde::Deserialize;
use serde_json::{Value, json};
use std::sync::Arc;

/// One printer: what it is, what it can print, what it is doing now and which spool is in it.
async fn device_view(dev: &Arc<dyn PrinterDevice>, spools: &[Spool], full: bool) -> Value {
    let info = dev.info();
    let profile = dev.profile();
    let status = match dev.status().await {
        Ok(s) => serde_json::to_value(s).unwrap_or(Value::Null),
        Err(e) => json!({"state": "offline", "error": e.to_string()}),
    };
    let loaded = spools
        .iter()
        .find(|s| s.loaded_in.as_ref() == Some(&info.id))
        .map(|s| serde_json::to_value(s).unwrap_or(Value::Null));
    let mut v = json!({
        "device_id": info.id,
        "name": info.name,
        "model": info.model,
        "state": status.get("state").cloned().unwrap_or(Value::Null),
        "preset_family": profile.preset_family,
        "materials": profile.materials,
        "can_record_time_lapse": profile.time_lapse,
        "build_volume_mm": {"x": profile.bed_mm[0], "y": profile.bed_mm[1], "z": profile.bed_mm[2]},
        "loaded_spool": loaded,
    });
    if full {
        v["driver"] = json!(info.driver);
        v["nozzle_diameter_mm"] = json!(profile.nozzle_mm);
        v["status"] = status;
    } else if let Some(p) = status.get("progress").filter(|p| !p.is_null()) {
        v["progress"] = p.clone();
    }
    v
}

async fn spools_or_empty(printing: &dyn PrintService) -> Vec<Spool> {
    match printing.spools().await {
        Ok(s) => s,
        Err(e) => {
            tracing::warn!(error = %e, "could not read spools for a device tool");
            vec![]
        }
    }
}

pub struct ListDevices {
    devices: Arc<dyn DeviceLookup>,
    printing: Arc<dyn PrintService>,
}

impl ListDevices {
    pub fn new(deps: &ToolDeps) -> Self {
        Self {
            devices: deps.devices.clone(),
            printing: deps.printing.clone(),
        }
    }
}

#[async_trait]
impl Tool for ListDevices {
    fn name(&self) -> &str {
        "list_devices"
    }
    fn description(&self) -> &str {
        "List the 3D printers this server controls. Read-only; it never changes anything. Call it first when \
         you need a `device_id` (you need one to request a print). For each printer you get: `device_id`, \
         `name`, `model`, `state` (offline, idle, preparing, printing, paused, finished, error or busy), \
         `preset_family` (the slicer preset family to use for it, pass it to `slice_model`), the `materials` \
         it supports, its `build_volume_mm` (the largest part that fits, x/y/z in millimetres), and the \
         `loaded_spool` (the filament in it, or null). A printer that is `printing` is busy: you can still \
         file a request for it, it will wait in the queue. Use `printer_status` for full detail on one printer."
    }
    fn input_schema(&self) -> Value {
        json!({"type": "object", "properties": {}, "additionalProperties": false})
    }
    fn capability(&self) -> Capability {
        Capability::ReadDevices
    }
    fn annotations(&self) -> Option<Value> {
        Some(json!({"readOnlyHint": true}))
    }
    async fn call(&self, _ctx: &ToolContext, _input: Value) -> Result<Value, ToolError> {
        let spools = spools_or_empty(&*self.printing).await;
        let devs = self.devices.list();
        let views = join_all(devs.iter().map(|d| device_view(d, &spools, false))).await;
        Ok(json!({
            "viewer": {"kind": "printer"},
            "count": views.len(),
            "devices": views,
            "note": if views.is_empty() { "No printers are registered. Tell the person; you cannot file a print request without one." } else { "" },
        }))
    }
}

pub struct PrinterStatus {
    devices: Arc<dyn DeviceLookup>,
    printing: Arc<dyn PrintService>,
}

impl PrinterStatus {
    pub fn new(deps: &ToolDeps) -> Self {
        Self {
            devices: deps.devices.clone(),
            printing: deps.printing.clone(),
        }
    }
}

#[derive(Deserialize)]
struct StatusInput {
    device_id: Option<String>,
}

#[async_trait]
impl Tool for PrinterStatus {
    fn name(&self) -> &str {
        "printer_status"
    }
    fn description(&self) -> &str {
        "Read the live status of one printer. Read-only. Returns `state` (offline, idle, preparing, printing, \
         paused, finished, error or busy), `progress` (0 to 1 while a job runs), current and total layer, \
         `remaining_s` (seconds left), nozzle and bed temperatures in degrees Celsius, the file being printed, \
         any message from the printer (such as an error), what the printer can do (build volume, nozzle size, \
         materials, preset family) and the `loaded_spool`. `device_id` comes from `list_devices`. If there is \
         only one printer you may leave `device_id` out. Whether the print bed is clear is NOT something the \
         printer reports; a person judges that, so never assume it."
    }
    fn input_schema(&self) -> Value {
        json!({
            "type": "object",
            "properties": {
                "device_id": {
                    "type": "string",
                    "description": "The printer's id from `list_devices`, such as `dev_...`. Optional when there is exactly one printer."
                }
            }
        })
    }
    fn capability(&self) -> Capability {
        Capability::ReadDevices
    }
    fn annotations(&self) -> Option<Value> {
        Some(json!({"readOnlyHint": true}))
    }
    async fn call(&self, _ctx: &ToolContext, input: Value) -> Result<Value, ToolError> {
        let input: StatusInput = parse_input(self.name(), input)?;
        let dev = pick_device(
            &*self.devices,
            input.device_id,
            "there is no status to read",
        )?;
        let spools = spools_or_empty(&*self.printing).await;
        let mut view = device_view(&dev, &spools, true).await;
        view["viewer"] = json!({"kind": "printer"});
        Ok(view)
    }
}

/// The printer a tool call means: the one named by `device_id`, or the only one when it is left out.
pub(super) fn pick_device(
    devices: &dyn DeviceLookup,
    device_id: Option<String>,
    purpose: &str,
) -> Result<Arc<dyn PrinterDevice>, ToolError> {
    match device_id.filter(|s| !s.trim().is_empty()) {
        Some(id) => devices.get(&DeviceId::from(id.trim())).ok_or_else(|| {
            ToolError::InvalidInput(format!(
                "There is no printer with id `{id}`. Known printers: {}. Call `list_devices` to see them.",
                known_ids(devices)
            ))
        }),
        None => {
            let mut all = devices.list();
            match all.len() {
                1 => Ok(all.remove(0)),
                0 => Err(ToolError::Failed(format!(
                    "No printers are registered, so {purpose}."
                ))),
                _ => Err(ToolError::InvalidInput(format!(
                    "There are several printers, so say which one with `device_id`. Known printers: {}.",
                    known_ids(devices)
                ))),
            }
        }
    }
}

pub struct PrinterSnapshot {
    devices: Arc<dyn DeviceLookup>,
}

impl PrinterSnapshot {
    pub fn new(deps: &ToolDeps) -> Self {
        Self {
            devices: deps.devices.clone(),
        }
    }
}

#[async_trait]
impl Tool for PrinterSnapshot {
    fn name(&self) -> &str {
        "printer_snapshot"
    }
    fn description(&self) -> &str {
        "Take one still photo with a printer's built-in camera and return it as an image. Read-only, but a camera \
         sees the person's room, so the person is asked to approve every call: call it only when you need to \
         look (is the first layer sticking, did the part come off, is something wrong with the print), never \
         for routine polling. The camera shows the print bed from the side, 640x360. It cannot tell you whether \
         the bed is clear for a new print: a person judges that, so never assume it from a photo. `device_id` \
         comes from `list_devices`; leave it out if there is only one printer. If it fails, the printer's \
         camera may be off or unreachable: use `printer_status` instead and tell the person."
    }
    fn input_schema(&self) -> Value {
        json!({
            "type": "object",
            "properties": {
                "device_id": {
                    "type": "string",
                    "description": "The printer's id from `list_devices`, such as `dev_...`. Optional when there is exactly one printer."
                }
            }
        })
    }
    fn capability(&self) -> Capability {
        Capability::Camera
    }
    fn annotations(&self) -> Option<Value> {
        Some(json!({"readOnlyHint": true}))
    }
    async fn call(&self, _ctx: &ToolContext, input: Value) -> Result<Value, ToolError> {
        let input: StatusInput = parse_input(self.name(), input)?;
        let dev = pick_device(
            &*self.devices,
            input.device_id,
            "there is no camera to read",
        )?;
        let jpeg = dev
            .snapshot()
            .await
            .map_err(|e| failed("The camera gave no picture", e))?;
        Ok(json!({
            "device_id": dev.info().id,
            "name": dev.info().name,
            "taken_at": physical_types::Ts::now(),
            "size_bytes": jpeg.len(),
            // The MCP layer sends this as an image, not as text.
            "image": {
                "mime_type": "image/jpeg",
                "data": base64::engine::general_purpose::STANDARD.encode(&jpeg),
            },
        }))
    }
}

fn known_ids(devices: &dyn DeviceLookup) -> String {
    let ids: Vec<String> = devices
        .list()
        .iter()
        .map(|d| format!("{} ({})", d.info().id, d.info().name))
        .collect();
    if ids.is_empty() {
        "none".into()
    } else {
        ids.join(", ")
    }
}

pub struct ListFilament {
    printing: Arc<dyn PrintService>,
}

impl ListFilament {
    pub fn new(deps: &ToolDeps) -> Self {
        Self {
            printing: deps.printing.clone(),
        }
    }
}

#[async_trait]
impl Tool for ListFilament {
    fn name(&self) -> &str {
        "list_filament"
    }
    fn description(&self) -> &str {
        "List the filament spools the person has registered. Read-only. Each spool has an `id` (pass it as \
         `spool_id` in `file_print_request` to say which spool the print expects), `material` (PLA, PETG, ...), \
         `color`, `brand`, `remaining_g` (estimated grams left), and `loaded_in` (the printer it is in now, or \
         null if it is on the shelf). Use this to choose a `material` that is actually available, and to check \
         that enough filament is left for the print (the sliced weight is in the slice result). Use `add_spool`, \
         `load_spool` and `remove_spool` to update the records when the person changes spools, `spool_history` \
         for how a balance came about, and `set_spool_weight` when the person says what is really left."
    }
    fn input_schema(&self) -> Value {
        json!({"type": "object", "properties": {}, "additionalProperties": false})
    }
    fn capability(&self) -> Capability {
        Capability::ReadDevices
    }
    fn annotations(&self) -> Option<Value> {
        Some(json!({"readOnlyHint": true}))
    }
    async fn call(&self, _ctx: &ToolContext, _input: Value) -> Result<Value, ToolError> {
        let spools = self
            .printing
            .spools()
            .await
            .map_err(|e| failed("Could not read the filament list", e))?;
        Ok(json!({"count": spools.len(), "spools": spools, "viewer": {"kind": "filament"}}))
    }
}
