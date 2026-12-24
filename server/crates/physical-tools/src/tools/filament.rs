//! Filament tools: record a spool you added, loaded or used up. `ManageFilament` (Design and Plan grant it).
//!
//! The server deducts grams from the loaded spool after each print, also one that ended early, so the person only
//! needs to say what they added, loaded or removed. That is an estimate: `set_spool_weight` puts it right, and
//! `spool_history` shows how it came about and works it out again.

use super::manage::print_error;
use super::{ToolDeps, parse_input};
use crate::queue::local_time;
use crate::{Tool, ToolContext, ToolError};
use async_trait::async_trait;
use physical_device::DeviceLookup;
use physical_printing::{PrintError, PrintService};
use physical_types::api::v1::AddSpool;
use physical_types::event::Actor;
use physical_types::permissions::Capability;
use physical_types::{DeviceId, SpoolId};
use serde::Deserialize;
use serde_json::{Value, json};
use std::sync::Arc;

pub struct AddSpoolTool {
    printing: Arc<dyn PrintService>,
}

impl AddSpoolTool {
    pub(super) fn new(deps: &ToolDeps) -> Self {
        Self {
            printing: deps.printing.clone(),
        }
    }
}

#[derive(Deserialize)]
struct AddInput {
    material: String,
    color: String,
    initial_g: f32,
    brand: Option<String>,
    diameter_mm: Option<f32>,
}

#[async_trait]
impl Tool for AddSpoolTool {
    fn name(&self) -> &str {
        "add_spool"
    }
    fn description(&self) -> &str {
        "Record a new filament spool the person has added to their stock. Use it when the person says they bought \
         or added a spool. Give the `material` (PLA, PETG, ...), its `color`, and `initial_g`, the grams of \
         filament on it when new (net, without the spool; the label says it). Optional: `brand` and \
         `diameter_mm` (1.75 is the usual size). Returns the spool's `id` for `load_spool`. The server deducts \
         what each print used from the loaded spool, so the remaining weight stays current."
    }
    fn input_schema(&self) -> Value {
        json!({
            "type": "object",
            "required": ["material", "color", "initial_g"],
            "properties": {
                "material": {"type": "string", "description": "Filament material, e.g. `PLA` or `PETG`."},
                "color": {"type": "string", "description": "Colour as the person names it, e.g. `black`."},
                "initial_g": {"type": "number", "exclusiveMinimum": 0, "maximum": 20000, "description": "Grams of filament when new, without the spool."},
                "brand": {"type": "string", "description": "Optional brand name."},
                "diameter_mm": {"type": "number", "minimum": 1, "maximum": 3, "description": "Optional filament diameter in mm. Usually 1.75."}
            },
            "additionalProperties": false
        })
    }
    fn capability(&self) -> Capability {
        Capability::ManageFilament
    }
    async fn call(&self, _ctx: &ToolContext, input: Value) -> Result<Value, ToolError> {
        let input: AddInput = parse_input(self.name(), input)?;
        let material = input.material.trim().to_string();
        let color = input.color.trim().to_string();
        if material.is_empty() || color.is_empty() {
            return Err(ToolError::InvalidInput(
                "`material` and `color` must not be empty. Say what the spool is, e.g. material `PLA`, color `black`."
                    .into(),
            ));
        }
        if !(input.initial_g > 0.0 && input.initial_g <= 20_000.0) {
            return Err(ToolError::InvalidInput(
                "`initial_g` must be the grams on the spool when new, more than 0 and at most 20000. Read it off the label."
                    .into(),
            ));
        }
        if let Some(d) = input.diameter_mm
            && !(d.is_finite() && (1.0..=3.0).contains(&d))
        {
            return Err(ToolError::InvalidInput(
                "`diameter_mm` must be between 1 and 3 mm (1.75 is the usual size).".into(),
            ));
        }
        let spool = self
            .printing
            .add_spool(AddSpool {
                material,
                color,
                brand: input
                    .brand
                    .map(|b| b.trim().to_string())
                    .filter(|b| !b.is_empty()),
                diameter_mm: input.diameter_mm,
                initial_g: input.initial_g,
            })
            .await
            .map_err(|e| print_error("Adding the spool", e))?;
        Ok(json!({
            "ok": true,
            "spool_id": spool.id,
            "spool": spool,
            "message": "The spool is recorded. Load it into a printer with `load_spool` when the person puts it on.",
        }))
    }
}

pub struct LoadSpool {
    printing: Arc<dyn PrintService>,
    devices: Arc<dyn DeviceLookup>,
}

impl LoadSpool {
    pub(super) fn new(deps: &ToolDeps) -> Self {
        Self {
            printing: deps.printing.clone(),
            devices: deps.devices.clone(),
        }
    }
}

#[derive(Deserialize)]
struct LoadInput {
    spool_id: String,
    device_id: Option<String>,
}

#[async_trait]
impl Tool for LoadSpool {
    fn name(&self) -> &str {
        "load_spool"
    }
    fn description(&self) -> &str {
        "Record that a spool is loaded in a printer, or unloaded back onto the shelf. Use it when the person says \
         they put a spool on or took it off a printer. Give the spool's `spool_id` (from `add_spool` or \
         `list_filament`) and `device_id` (from `list_devices`) to mark it loaded in that printer, or omit \
         `device_id` to mark it unloaded. The next print on that printer uses the loaded spool's grams."
    }
    fn input_schema(&self) -> Value {
        json!({
            "type": "object",
            "required": ["spool_id"],
            "properties": {
                "spool_id": {"type": "string", "description": "The spool's id from `list_filament`."},
                "device_id": {"type": "string", "description": "Optional: the printer the spool is loaded in, from `list_devices`. Omit to mark the spool unloaded."}
            },
            "additionalProperties": false
        })
    }
    fn capability(&self) -> Capability {
        Capability::ManageFilament
    }
    async fn call(&self, _ctx: &ToolContext, input: Value) -> Result<Value, ToolError> {
        let input: LoadInput = parse_input(self.name(), input)?;
        let spool_id = SpoolId::from(input.spool_id.trim());
        let device_id = input
            .device_id
            .filter(|d| !d.trim().is_empty())
            .map(|d| DeviceId::from(d.trim()));
        if let Some(device) = device_id.as_ref().filter(|d| self.devices.get(d).is_none()) {
            return Err(ToolError::InvalidInput(format!(
                "There is no printer with id `{device}`. Call `list_devices` for the ids."
            )));
        }
        self.printing
            .load_spool(&spool_id, device_id.clone())
            .await
            .map_err(|e| match e {
                PrintError::NotFound(_) => ToolError::InvalidInput(format!(
                    "There is no spool `{spool_id}`. Call `list_filament` for the spool ids, or `add_spool` to record one."
                )),
                other => print_error("Loading the spool", other),
            })?;
        let message = if device_id.is_some() {
            "The spool is recorded as loaded."
        } else {
            "The spool is recorded as unloaded."
        };
        Ok(json!({
            "ok": true,
            "spool_id": spool_id,
            "device_id": device_id,
            "message": message,
        }))
    }
}

fn spool_error(what: &str, id: &SpoolId, e: PrintError) -> ToolError {
    match e {
        PrintError::NotFound(_) => ToolError::InvalidInput(format!(
            "There is no spool `{id}`. Call `list_filament` for the spool ids."
        )),
        PrintError::Refused(why) => ToolError::Failed(format!("{what} was refused: {why}.")),
        other => print_error(what, other),
    }
}

pub struct SetSpoolWeight {
    printing: Arc<dyn PrintService>,
}

impl SetSpoolWeight {
    pub(super) fn new(deps: &ToolDeps) -> Self {
        Self {
            printing: deps.printing.clone(),
        }
    }
}

#[derive(Deserialize)]
struct WeightInput {
    spool_id: String,
    remaining_g: f32,
    note: Option<String>,
}

#[async_trait]
impl Tool for SetSpoolWeight {
    fn name(&self) -> &str {
        "set_spool_weight"
    }
    fn description(&self) -> &str {
        "Set how many grams of filament are left on a spool, replacing the server's estimate. Use it when the person \
         weighed the spool or says how much is left, or agrees to the `recalculated_g` of `spool_history`. Never make \
         a number up. `remaining_g` is the filament alone: if the person put the whole spool on a scale, ask what the \
         empty spool weighs and subtract it. Say in `note` how the number was found, e.g. `812 g on the scale, empty \
         spool 172 g`. Refused while a print runs from the spool. The old balance stays in the history."
    }
    fn input_schema(&self) -> Value {
        json!({
            "type": "object",
            "required": ["spool_id", "remaining_g"],
            "properties": {
                "spool_id": {"type": "string", "description": "The spool's id from `list_filament`."},
                "remaining_g": {"type": "number", "minimum": 0, "maximum": 20000, "description": "Grams of filament left, without the empty spool."},
                "note": {"type": "string", "maxLength": 300, "description": "How the number was found."}
            },
            "additionalProperties": false
        })
    }
    fn capability(&self) -> Capability {
        Capability::ManageFilament
    }
    async fn call(&self, _ctx: &ToolContext, input: Value) -> Result<Value, ToolError> {
        let input: WeightInput = parse_input(self.name(), input)?;
        let id = SpoolId::from(input.spool_id.trim());
        let spool = self
            .printing
            .set_spool_weight(&id, input.remaining_g, input.note, Actor::Agent)
            .await
            .map_err(|e| spool_error("Setting the weight", &id, e))?;
        Ok(json!({"ok": true, "spool": spool, "message": "The weight is recorded."}))
    }
}

pub struct SpoolHistoryTool {
    printing: Arc<dyn PrintService>,
}

impl SpoolHistoryTool {
    pub(super) fn new(deps: &ToolDeps) -> Self {
        Self {
            printing: deps.printing.clone(),
        }
    }
}

#[async_trait]
impl Tool for SpoolHistoryTool {
    fn name(&self) -> &str {
        "spool_history"
    }
    fn description(&self) -> &str {
        "Everything logged about one spool, oldest first, and its balance worked out again from that. Read-only. Use it \
         when the person asks where the filament went or doubts a balance. Each entry has the balance after it \
         (`remaining_g`). A `print` entry has the `grams` deducted, how far the print got (`reach`) and the `basis`: \
         `whole_print` is the sliced weight, `layer` is worked out from the G-code up to the layer it reached, \
         `progress` is a rough share, `unknown` means nothing was deducted. `recalculated_g` at the top starts from \
         the last time the weight was set by hand; `unknown_prints` counts prints it could not include, so the real \
         balance is lower. To record it, ask the person, then call `set_spool_weight`. Works for removed spools too."
    }
    fn input_schema(&self) -> Value {
        json!({
            "type": "object",
            "required": ["spool_id"],
            "properties": {
                "spool_id": {"type": "string", "description": "The spool's id from `list_filament`."}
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
        let input: super::manage::SpoolIdInput = parse_input(self.name(), input)?;
        let id = SpoolId::from(input.spool_id.trim());
        let history = self
            .printing
            .spool_history(&id)
            .await
            .map_err(|e| spool_error("Reading the history", &id, e))?;
        let times: Vec<String> = history.entries.iter().map(|e| local_time(e.ts)).collect();
        let mut out =
            serde_json::to_value(history).map_err(|e| super::failed("Reading the history", e))?;
        if let Some(entries) = out["entries"].as_array_mut() {
            for (entry, at) in entries.iter_mut().zip(times) {
                entry["ts"] = at.into();
            }
        }
        Ok(out)
    }
}

pub struct RemoveSpool {
    printing: Arc<dyn PrintService>,
}

impl RemoveSpool {
    pub(super) fn new(deps: &ToolDeps) -> Self {
        Self {
            printing: deps.printing.clone(),
        }
    }
}

#[async_trait]
impl Tool for RemoveSpool {
    fn name(&self) -> &str {
        "remove_spool"
    }
    fn description(&self) -> &str {
        "Remove a spool from the stock records. Use it when the person says a spool is used up and gone, or was \
         recorded by mistake. Give its `spool_id` from `list_filament`. The record is removed; past prints keep \
         their history."
    }
    fn input_schema(&self) -> Value {
        json!({
            "type": "object",
            "required": ["spool_id"],
            "properties": {
                "spool_id": {"type": "string", "description": "The spool's id from `list_filament`."}
            },
            "additionalProperties": false
        })
    }
    fn capability(&self) -> Capability {
        Capability::ManageFilament
    }
    async fn call(&self, _ctx: &ToolContext, input: Value) -> Result<Value, ToolError> {
        let input: super::manage::SpoolIdInput = parse_input(self.name(), input)?;
        let spool_id = SpoolId::from(input.spool_id.trim());
        self.printing
            .remove_spool(&spool_id)
            .await
            .map_err(|e| match e {
                PrintError::NotFound(_) => ToolError::InvalidInput(format!(
                    "There is no spool `{spool_id}`. Call `list_filament` for the spool ids."
                )),
                other => print_error("Removing the spool", other),
            })?;
        Ok(
            json!({"ok": true, "spool_id": spool_id, "message": "The spool is removed from the stock."}),
        )
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::testkit::*;
    use physical_types::permissions::PermissionMode;

    #[tokio::test]
    async fn add_load_and_remove_a_spool() {
        let f = Fixture::new();
        let deps = f.deps();
        let ctx = f.ctx(PermissionMode::Design);
        let added = AddSpoolTool::new(&deps)
            .call(
                &ctx,
                json!({"material": " PETG ", "color": "black", "initial_g": 1000, "brand": "  "}),
            )
            .await
            .unwrap();
        let id = added["spool_id"].as_str().unwrap().to_string();
        assert_eq!(added["spool"]["material"], "PETG");
        assert_eq!(added["spool"]["remaining_g"], 1000.0);
        assert!(
            added["spool"]["brand"].is_null(),
            "a blank brand is no brand"
        );

        let loaded = LoadSpool::new(&deps)
            .call(&ctx, json!({"spool_id": id, "device_id": "dev_one"}))
            .await
            .unwrap();
        assert!(loaded["message"].as_str().unwrap().contains("loaded"));
        assert_eq!(
            f.printing.spools.lock().unwrap()[0].loaded_in,
            Some(DeviceId::from("dev_one"))
        );

        let unloaded = LoadSpool::new(&deps)
            .call(&ctx, json!({"spool_id": id}))
            .await
            .unwrap();
        assert!(unloaded["message"].as_str().unwrap().contains("unloaded"));
        assert_eq!(f.printing.spools.lock().unwrap()[0].loaded_in, None);

        RemoveSpool::new(&deps)
            .call(&ctx, json!({"spool_id": id}))
            .await
            .unwrap();
        assert!(f.printing.spools.lock().unwrap().is_empty());
        assert_eq!(
            f.printing.called(),
            vec!["add_spool", "load_spool", "load_spool", "remove_spool"]
        );
    }

    #[tokio::test]
    async fn bad_spools_are_refused_with_what_to_do() {
        let f = Fixture::new();
        let deps = f.deps();
        let ctx = f.ctx(PermissionMode::Plan);
        for bad in [
            json!({"material": "PLA", "color": "", "initial_g": 1000}),
            json!({"material": "PLA", "color": "red", "initial_g": 0}),
            json!({"material": "PLA", "color": "red", "initial_g": 50000}),
            json!({"material": "PLA", "color": "red", "initial_g": 1000, "diameter_mm": 0.5}),
            json!({"material": "PLA", "color": "red", "initial_g": 1000, "diameter_mm": 5.0}),
        ] {
            assert!(matches!(
                AddSpoolTool::new(&deps).call(&ctx, bad).await,
                Err(ToolError::InvalidInput(_))
            ));
        }
        assert!(f.printing.called().is_empty());

        let err = LoadSpool::new(&deps)
            .call(&ctx, json!({"spool_id": "spool_none"}))
            .await
            .unwrap_err();
        assert!(matches!(err, ToolError::InvalidInput(m) if m.contains("list_filament")));
        let err = LoadSpool::new(&deps)
            .call(
                &ctx,
                json!({"spool_id": "spool_none", "device_id": "dev_nope"}),
            )
            .await
            .unwrap_err();
        assert!(matches!(err, ToolError::InvalidInput(m) if m.contains("list_devices")));
        let err = RemoveSpool::new(&deps)
            .call(&ctx, json!({"spool_id": "spool_none"}))
            .await
            .unwrap_err();
        assert!(matches!(err, ToolError::InvalidInput(_)));
    }

    #[tokio::test]
    async fn a_weight_is_set_and_the_history_read() {
        let f = Fixture::new();
        let (_, id) = f.seed();
        let deps = f.deps();
        let ctx = f.ctx(PermissionMode::Design);
        let set = SetSpoolWeight::new(&deps);
        let out = set
            .call(
                &ctx,
                json!({"spool_id": id, "remaining_g": 640, "note": "scale"}),
            )
            .await
            .unwrap();
        assert_eq!(out["spool"]["remaining_g"], 640.0);
        let err = set
            .call(&ctx, json!({"spool_id": id, "remaining_g": 1200}))
            .await
            .unwrap_err();
        assert!(matches!(err, ToolError::Failed(m) if m.contains("refused")));

        let read = SpoolHistoryTool::new(&deps);
        let out = read.call(&ctx, json!({"spool_id": id})).await.unwrap();
        assert_eq!(out["spool"]["id"], id.as_str());
        assert_eq!(out["recalculated_g"], 640.0);
        for (tool, input) in [
            (
                &set as &dyn Tool,
                json!({"spool_id": "spool_none", "remaining_g": 1}),
            ),
            (&read as &dyn Tool, json!({"spool_id": "spool_none"})),
        ] {
            let err = tool.call(&ctx, input).await.unwrap_err();
            assert!(matches!(err, ToolError::InvalidInput(m) if m.contains("list_filament")));
        }
    }
}
