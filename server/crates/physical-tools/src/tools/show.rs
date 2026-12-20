//! `show_card`: put a card in the chat because the person asked to see something. The reading tools draw none, so an
//! agent can check the printer or rebuild a model as often as it needs without filling the chat.

use super::{ToolDeps, devices, is_sha256, parse_input, print, viewer, viewer_meta};
use crate::{Tool, ToolContext, ToolError};
use async_trait::async_trait;
use physical_types::permissions::Capability;
use serde::Deserialize;
use serde_json::{Value, json};

pub struct ShowCard {
    queue: print::QueueStatus,
    printers: devices::ListDevices,
    filament: devices::ListFilament,
}

impl ShowCard {
    pub(super) fn new(deps: &ToolDeps) -> Self {
        Self {
            queue: print::QueueStatus::new(deps),
            printers: devices::ListDevices::new(deps),
            filament: devices::ListFilament::new(deps),
        }
    }
}

#[derive(Deserialize)]
#[serde(rename_all = "snake_case")]
enum View {
    Queue,
    Printers,
    Filament,
    Model,
}

#[derive(Deserialize)]
struct Input {
    view: View,
    model_sha256: Option<String>,
}

#[async_trait]
impl Tool for ShowCard {
    fn name(&self) -> &str {
        "show_card"
    }
    fn description(&self) -> &str {
        "Show the person a card in the chat (Claude and Codex threads only; in any other agent no card appears, so \
         answer in words). Call it ONLY when they ask to see something, and at most once per \
         answer. `view`: `queue` (the live print queue, with the buttons to start, reorder and remove), \
         `printers`, `filament`, or `model` (a 3D view they can rotate; give `model_sha256`, the `stl_sha256` \
         from `cad_build`). To read any of this yourself use `queue_status`, `list_devices` or `list_filament`, \
         which show nothing. A filed print request already has its own card: do not show another for it."
    }
    fn input_schema(&self) -> Value {
        json!({
            "type": "object",
            "required": ["view"],
            "properties": {
                "view": {"type": "string", "enum": ["queue", "printers", "filament", "model"]},
                "model_sha256": {"type": "string", "description": "For `model`: the `stl_sha256` from `cad_build`."}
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
            View::Queue => self.queue.call(ctx, json!({})).await,
            View::Printers => self.printers.call(ctx, json!({})).await,
            View::Filament => self.filament.call(ctx, json!({})).await,
            View::Model => {
                let sha = input
                    .model_sha256
                    .map(|s| s.trim().to_ascii_lowercase())
                    .filter(|s| is_sha256(s))
                    .ok_or_else(|| {
                        ToolError::InvalidInput(
                            "`model` needs `model_sha256`: the `stl_sha256` from `cad_build`."
                                .into(),
                        )
                    })?;
                Ok(json!({"viewer": viewer("model", &sha)}))
            }
        }
    }
}
