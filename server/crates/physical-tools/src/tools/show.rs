//! `show_card`: put a card in the chat because the person asked to see something. The reading tools draw none, so an
//! agent can check the printer or rebuild a model as often as it needs without filling the chat.

use super::{ToolDeps, devices, is_sha256, parse_input, preview, print, viewer, viewer_meta};
use crate::{Tool, ToolContext, ToolError};
use async_trait::async_trait;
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
}

impl ShowCard {
    pub(super) fn new(deps: &ToolDeps) -> Self {
        Self {
            queue: print::QueueStatus::new(deps),
            printers: devices::ListDevices::new(deps),
            filament: devices::ListFilament::new(deps),
            blobs: deps.blobs.clone(),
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
         answer. `view`: `queue` (the live print queue, with the buttons to start, reorder and remove), \
         `printers`, `filament`, `design` or `model` (a 3D view they can rotate; give `model_sha256`, the \
         `stl_sha256` from `cad_build`). `design` (give `design_sha256` from `cad_build`) is for anything you \
         built: its parts and sizes, a section, measuring, how it works, how to put it together, and the person \
         can point at a spot and send you a change. Also show it once, without being asked, when a design of \
         several parts is ready for the person to judge, not after every build. `tab` is what it opens with: \
         `parts`, `moves` or `steps`. To read any of this yourself use `queue_status`, `list_devices` or `list_filament`, \
         which show nothing. A filed print request already has its own card: do not show another for it."
    }
    fn input_schema(&self) -> Value {
        json!({
            "type": "object",
            "required": ["view"],
            "properties": {
                "view": {"type": "string", "enum": ["queue", "printers", "filament", "model", "design"]},
                "model_sha256": {"type": "string", "description": "For `model`: the `stl_sha256` from `cad_build`."},
                "design_sha256": {"type": "string", "description": "For `design`: the `design_sha256` from `cad_build`."},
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
    use crate::testkit::Fixture;
    use physical_store::BlobStore;
    use physical_types::permissions::PermissionMode;
    use serde_json::json;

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
