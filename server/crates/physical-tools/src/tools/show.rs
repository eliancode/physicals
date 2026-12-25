//! `show_card`: put a card in the chat because the person asked to see something. The reading tools draw none, so an
//! agent can check the printer or rebuild a model as often as it needs without filling the chat.

use super::{
    ToolDeps, devices, failed, is_sha256, parse_input, preview, print, viewer, viewer_meta,
};
use crate::queue::print_now;
use crate::{Tool, ToolContext, ToolError};
use async_trait::async_trait;
use physical_device::DeviceLookup;
use physical_printing::PrintService;
use physical_store::BlobStore;
use physical_types::permissions::Capability;
use serde::{Deserialize, Serialize};
use serde_json::{Value, json};
use std::sync::Arc;

pub struct ShowCard {
    queue: print::QueueStatus,
    printers: devices::ListDevices,
    filament: devices::ListFilament,
    blobs: Arc<dyn BlobStore>,
    devices: Arc<dyn DeviceLookup>,
    printing: Arc<dyn PrintService>,
}

impl ShowCard {
    pub(super) fn new(deps: &ToolDeps) -> Self {
        Self {
            queue: print::QueueStatus::new(deps),
            printers: devices::ListDevices::new(deps),
            filament: devices::ListFilament::new(deps),
            blobs: deps.blobs.clone(),
            devices: deps.devices.clone(),
            printing: deps.printing.clone(),
        }
    }

    /// What `device_id` is printing, or the one printer that is printing when it is left out.
    async fn print(&self, device_id: Option<String>) -> Result<Value, ToolError> {
        let devices = match device_id {
            Some(_) => vec![devices::pick_device(
                &*self.devices,
                device_id,
                "nothing is printing",
            )?],
            None => self.devices.list(),
        };
        let (mut jobs, mut without) = (vec![], vec![]);
        for device in devices {
            let now = print_now(&*self.printing, &*device)
                .await
                .map_err(|e| failed("Could not read the print", e))?;
            if now["file"].is_null() {
                without.push(format!("{} is {}", now["printer"], now["state"]));
            } else {
                jobs.push(now);
            }
        }
        // A finished job stays on its printer until the next one; it does not compete with a running one.
        let over = |v: &Value| v["state"] == "finished" || v["state"] == "stopped";
        if jobs.iter().any(|v| !over(v)) {
            jobs.retain(|v| !over(v));
        }
        match jobs.len() {
            1 => Ok(jobs.remove(0)),
            0 => Err(ToolError::Failed(format!(
                "Nothing is printing, so there is no card to show: tell the person. {}",
                without.join(", ")
            ))),
            _ => {
                let ids: Vec<String> = jobs.iter().map(|v| v["device_id"].to_string()).collect();
                Err(ToolError::InvalidInput(format!(
                    "Several printers are printing, so say which one with `device_id`: {}.",
                    ids.join(", ")
                )))
            }
        }
    }
}

#[derive(Deserialize)]
#[serde(rename_all = "snake_case")]
enum View {
    Print,
    Queue,
    Printers,
    Filament,
    Model,
    Design,
}

/// What a design card opens with.
#[derive(Deserialize, Serialize, Clone, Copy)]
#[serde(rename_all = "snake_case")]
enum Tab {
    Parts,
    Moves,
    Steps,
}

#[derive(Deserialize)]
struct Input {
    view: View,
    model_sha256: Option<String>,
    design_sha256: Option<String>,
    tab: Option<Tab>,
    device_id: Option<String>,
}

/// The hash the agent gave for `view`, checked.
fn hash(view: &str, field: &str, given: Option<String>) -> Result<String, ToolError> {
    given
        .map(|s| s.trim().to_ascii_lowercase())
        .filter(|s| is_sha256(s))
        .ok_or_else(|| {
            let from = if view == "model" { "stl_sha256" } else { field };
            ToolError::InvalidInput(format!(
                "`{view}` needs `{field}`: the `{from}` from `cad_build`."
            ))
        })
}

#[async_trait]
impl Tool for ShowCard {
    fn name(&self) -> &str {
        "show_card"
    }
    fn description(&self) -> &str {
        "Show the person a card in the chat (Claude and Codex threads only; in any other agent no card appears, so \
         answer in words). Call it ONLY when they ask to see something, and at most once per \
         answer. `view`: `print` (the print that is running, live: its layers in 3D with the unprinted ones as a \
         ghost, percentage and time left; use it for \"how is the print going\" or \"show me the print\"), `queue` (the live print queue, with the buttons to start, reorder and remove), \
         `printers`, `filament`, `design` or `model` (a 3D view they can rotate; give `model_sha256`, the \
         `stl_sha256` from `cad_build`). `design` (give `design_sha256` from `cad_build`) is for anything you \
         built: its parts and sizes, a section, measuring, how it works, how to put it together, and the person \
         can point at a spot and send you a change. Also show it once, without being asked, when a design of \
         several parts is ready for the person to judge, not after every build. `tab` is what it opens with: \
         `parts`, `moves` or `steps`. To read any of this yourself use `queue_status`, `list_devices` or `list_filament`, \
         which show nothing. A filed print request already has its own card: do not show another for it, except `print` while it runs."
    }
    fn input_schema(&self) -> Value {
        json!({
            "type": "object",
            "required": ["view"],
            "properties": {
                "view": {"type": "string", "enum": ["print", "queue", "printers", "filament", "model", "design"]},
                "model_sha256": {"type": "string", "description": "For `model`: the `stl_sha256` from `cad_build`."},
                "design_sha256": {"type": "string", "description": "For `design`: the `design_sha256` from `cad_build`."},
                "device_id": {"type": "string", "description": "For `print`: the printer. Needed only when several are printing."},
                "tab": {"type": "string", "enum": ["parts", "moves", "steps"], "description": "For `design`: what the card opens with. Default `parts`."}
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
    fn meta(&self) -> Option<Value> {
        Some(viewer_meta())
    }
    async fn call(&self, ctx: &ToolContext, input: Value) -> Result<Value, ToolError> {
        let input: Input = parse_input(self.name(), input)?;
        match input.view {
            View::Print => {
                self.print(input.device_id.filter(|s| !s.trim().is_empty()))
                    .await
            }
            View::Queue => self.queue.call(ctx, json!({})).await,
            View::Printers => self.printers.call(ctx, json!({})).await,
            View::Filament => self.filament.call(ctx, json!({})).await,
            View::Model => {
                let sha = hash("model", "model_sha256", input.model_sha256)?;
                Ok(json!({"viewer": viewer("model", &sha)}))
            }
            View::Design => {
                let sha = hash("design", "design_sha256", input.design_sha256)?;
                let stored = self.blobs.get(&sha).await;
                if !stored.is_ok_and(|data| preview::is_design(&data)) {
                    return Err(ToolError::InvalidInput(format!(
                        "`{sha}` is not a design. Pass the `design_sha256` of your last `cad_build`, not `stl_sha256`."
                    )));
                }
                let tab = input.tab.unwrap_or(Tab::Parts);
                Ok(json!({"viewer": viewer("design", &sha), "tab": tab}))
            }
        }
    }
}

#[cfg(test)]
mod tests {
    use crate::testkit::{FakeDevices, FakePrinter, Fixture};
    use physical_store::BlobStore;
    use physical_types::device::PrinterState;
    use physical_types::permissions::PermissionMode;
    use physical_types::printing::PrintRequestState;
    use serde_json::json;

    #[tokio::test]
    async fn the_print_card_finds_the_running_file_even_when_its_request_is_over() {
        let mut f = Fixture::new();
        f.devices = std::sync::Arc::new(FakeDevices(vec![
            FakePrinter::new("dev_one", PrinterState::Idle),
            FakePrinter::new("dev_two", PrinterState::Printing),
        ]));
        let (r, ctx) = (f.registry(), f.ctx(PermissionMode::Ask));
        let show = async |args| r.invoke(&ctx, "show_card", args).await;

        // The server does not know the file: the numbers, without layers to draw.
        let out = show(json!({"view": "print"})).await.unwrap();
        assert_eq!(out["viewer"], json!({"kind": "print"}));
        assert_eq!(out["device_id"], "dev_two");
        assert_eq!(out["file"], "benchy.gcode");
        assert_eq!((&out["percent"], &out["layer"]), (&json!(42), &json!(10)));

        // Started again on the printer's screen after its request was done.
        let id = f.put_request("dev_two", PrintRequestState::Done);
        for request in f.printing.requests.lock().unwrap().iter_mut() {
            request.file_name = Some("benchy".into());
        }
        let out = show(json!({"view": "print"})).await.unwrap();
        assert_eq!(out["request_id"], json!(id));
        assert_eq!(
            out["viewer"]["args"],
            json!({"kind": "gcode", "sha256": "c".repeat(64)})
        );

        let err = show(json!({"view": "print", "device_id": "dev_one"}))
            .await
            .unwrap_err();
        assert!(err.to_string().contains("Nothing is printing"), "{err}");
    }

    #[tokio::test]
    async fn a_design_card_needs_a_design() {
        let f = Fixture::new();
        let (r, ctx) = (f.registry(), f.ctx(PermissionMode::Ask));
        let put =
            async |data: &'static str| f.blobs.put(data.into(), None, None).await.unwrap().sha256;
        let design = put(r#"{"format":"physical-design","version":1}"#).await;
        let args = json!({"view": "design", "design_sha256": design, "tab": "steps"});
        let out = r.invoke(&ctx, "show_card", args).await.unwrap();
        assert_eq!(
            out["viewer"]["args"],
            json!({"kind": "design", "sha256": design})
        );
        assert_eq!(out["tab"], "steps");

        for bad in [
            json!(put("solid part").await),
            json!("0".repeat(64)),
            json!("x"),
            json!(null),
        ] {
            let args = json!({"view": "design", "design_sha256": bad});
            let err = r.invoke(&ctx, "show_card", args).await.unwrap_err();
            assert!(err.to_string().contains("design_sha256"), "{err}");
        }
    }
}
