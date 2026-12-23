//! `preview_data`: the pages of a design, model or G-code that the viewer MCP App (`apps/viewer.html`) draws.
//!
//! Only the app calls it (`_meta.ui.visibility = ["app"]`): it asks the host to call this tool, one page at a time.
//! The host refuses once the thread that made the view has stopped, so the app then fetches the same pages from
//! `GET /viewer/data` (see `mcp.rs`). A file is parsed once into all its pages and the last few files are kept, so
//! paging through a large G-code does not parse it again per page.

use super::parse_input;
use crate::{McpResource, Tool, ToolContext, ToolError};
use async_trait::async_trait;
use axum::extract::{Query, State};
use axum::http::{StatusCode, header};
use axum::response::{IntoResponse, Response};
use axum::routing::get;
use axum::{Json, Router};
use base64::Engine;
use base64::engine::general_purpose::STANDARD;
use physical_gcode::preview;
use physical_store::BlobStore;
use physical_types::permissions::Capability;
use serde::Deserialize;
use serde_json::{Value, json};
use sha2::{Digest, Sha256};
use std::collections::VecDeque;
use std::sync::{Arc, Mutex};

/// How many parsed files are kept.
const CACHE_FILES: usize = 4;
/// A page of a design in bytes; the MCP result limit is ~200 KB, and its quotes are escaped once more.
const DESIGN_PAGE_BYTES: usize = 120_000;

/// The workbench (`apps/viewer.html`) as this server has it now. It is served to any web page, so it has no card token
/// in it: the card fills in its own.
#[derive(Clone)]
pub struct ViewerApp {
    server_url: String,
    html: Arc<str>,
    /// Changes when `html` does.
    version: Arc<str>,
}

impl ViewerApp {
    /// `server_url` is this server (`http://host:port`), where the app fetches its data.
    pub fn new(server_url: &str) -> Self {
        // Keep the typeface and its licence in the app, including for offline queue and status cards.
        let geist = STANDARD.encode(include_bytes!("../../../../apps/fonts/geist-latin.woff2"));
        let html = include_str!("../../../../apps/viewer.html")
            .replace("__VIEWER_DATA_URL__", &format!("{server_url}/viewer/data"))
            .replace(
                "__VIEWER_QUEUE_URL__",
                &format!("{server_url}/viewer/queue"),
            )
            .replace(
                "__GEIST_LICENSE__",
                include_str!("../../../../apps/fonts/Geist-OFL.txt"),
            )
            .replace("__GEIST_WOFF2__", &geist);
        Self {
            server_url: server_url.to_string(),
            version: hex::encode(Sha256::digest(&html)).into(),
            html: html.into(),
        }
    }

    /// The card as an MCP resource: `apps/card.html` around this workbench. The host saves it with each card, and from
    /// then on the card asks [`Self::router`] for a newer workbench. The workbench loads three.js from jsdelivr and
    /// fetches from this server; the CSP must declare both, and a saved card keeps the CSP it was made with, so a
    /// newer workbench cannot use further hosts in old cards.
    ///
    /// `card_token` lets the queue card read the queue and start prints (see [`crate::card_router`]); empty means the
    /// card only shows what the tool result said.
    pub fn resource(&self, card_token: &str) -> McpResource {
        // Inside a script element `<` could end it, so it goes in escaped.
        let app = Value::from(&*self.html).to_string().replace('<', "\\u003c");
        McpResource {
            uri: super::VIEWER_URI.to_string(),
            name: "Physical tools workbench".to_string(),
            mime_type: "text/html;profile=mcp-app".to_string(),
            text: include_str!("../../../../apps/card.html")
                .replace("__CARD_SERVER__", &self.server_url)
                .replace("__CARD_TOKEN__", card_token)
                .replace("__CARD_VERSION__", &self.version)
                .replace("__CARD_APP__", &app),
            meta: Some(json!({
                "ui": {
                    "csp": {"resourceDomains": ["https://cdn.jsdelivr.net"], "connectDomains": [self.server_url]},
                    "prefersBorder": true
                }
            })),
        }
    }

    /// `GET /viewer/app?have=<version>`: the workbench for a saved card, or `204` when the card already has it. Saved
    /// cards rely on this answer, so it can gain fields but not change.
    pub fn router(&self) -> Router {
        Router::new()
            .route("/viewer/app", get(current_app))
            .with_state(self.clone())
    }
}

#[derive(Deserialize)]
struct Have {
    #[serde(default)]
    have: String,
}

async fn current_app(State(app): State<ViewerApp>, Query(q): Query<Have>) -> Response {
    // The card's frame is sandboxed, so its origin is `null`.
    let cors = [(header::ACCESS_CONTROL_ALLOW_ORIGIN, "*")];
    if q.have == *app.version {
        return (StatusCode::NO_CONTENT, cors).into_response();
    }
    let body = json!({"app": "physical-viewer", "version": &*app.version, "html": &*app.html});
    (cors, Json(body)).into_response()
}

/// The pages of one file. Simulation results can be large, so their pages are kept as JSON text (a tenth of the
/// memory of parsed values) and parsed one at a time.
enum Paged {
    Values(Vec<Value>),
    Text(Vec<String>),
}

impl Paged {
    fn len(&self) -> usize {
        match self {
            Paged::Values(v) => v.len(),
            Paged::Text(t) => t.len(),
        }
    }

    fn page(&self, n: usize) -> Option<Value> {
        match self {
            Paged::Values(v) => v.get(n).cloned(),
            Paged::Text(t) => t.get(n).and_then(|s| serde_json::from_str(s).ok()),
        }
    }
}

type Pages = Arc<Paged>;

/// Whether a stored file is the design card's data, as the CAD worker writes it.
pub(super) fn is_design(data: &[u8]) -> bool {
    #[derive(Deserialize)]
    struct Head {
        format: String,
        version: u32,
    }
    serde_json::from_slice::<Head>(data)
        .is_ok_and(|h| h.format == "physical-design" && h.version == 1)
}

/// A design is one JSON document, cut into pieces of text that the app joins again.
fn design_pages(data: &[u8]) -> Result<Vec<Value>, String> {
    if !is_design(data) {
        return Err("the stored file is not a design".into());
    }
    let mut rest = std::str::from_utf8(data).map_err(|e| e.to_string())?;
    let mut pieces = Vec::new();
    while !rest.is_empty() {
        let (piece, tail) = rest.split_at(rest.floor_char_boundary(DESIGN_PAGE_BYTES));
        pieces.push(piece);
        rest = tail;
    }
    let pages = pieces.len();
    let page = |(n, text)| {
        let next = (n + 1 < pages).then_some(n + 1);
        json!({"kind": "design", "page": n, "next_page": next, "page_count": pages, "text": text})
    };
    Ok(pieces.into_iter().enumerate().map(page).collect())
}

pub struct PreviewData {
    blobs: Arc<dyn BlobStore>,
    cache: Mutex<VecDeque<(String, Pages)>>,
}

impl PreviewData {
    pub fn new(deps: &super::ToolDeps) -> Self {
        Self {
            blobs: deps.blobs.clone(),
            cache: Mutex::new(VecDeque::new()),
        }
    }

    fn cached(&self, key: &str) -> Option<Pages> {
        let cache = self.cache.lock().unwrap_or_else(|e| e.into_inner());
        cache.iter().find(|(k, _)| k == key).map(|(_, p)| p.clone())
    }

    fn remember(&self, key: String, pages: Pages) {
        let mut cache = self.cache.lock().unwrap_or_else(|e| e.into_inner());
        cache.retain(|(k, _)| *k != key);
        cache.push_front((key, pages));
        cache.truncate(CACHE_FILES);
    }

    async fn pages(&self, kind: &str, sha256: &str) -> Result<Pages, ToolError> {
        let key = format!("{kind}:{sha256}");
        if let Some(p) = self.cached(&key) {
            return Ok(p);
        }
        let data = self.blobs.get(sha256).await.map_err(|e| {
            ToolError::InvalidInput(format!("No stored file with sha256 `{sha256}`: {e}"))
        })?;
        let kind_owned = kind.to_string();
        let pages = tokio::task::spawn_blocking(move || match kind_owned.as_str() {
            "gcode" => Ok(Paged::Values(preview::gcode_pages(
                &String::from_utf8_lossy(&data),
            ))),
            "design" => design_pages(&data).map(Paged::Values),
            "simulation" => {
                let r: physical_sim_results::SimResult = serde_json::from_slice(&data)
                    .map_err(|e| format!("the stored file is not a simulation result: {e}"))?;
                Ok(Paged::Text(
                    physical_sim_results::pages(&r)
                        .iter()
                        .map(Value::to_string)
                        .collect(),
                ))
            }
            _ => preview::stl_pages(&data)
                .map(Paged::Values)
                .map_err(|e| e.to_string()),
        })
        .await
        .map_err(|e| ToolError::Failed(format!("preview parsing stopped: {e}")))?
        .map_err(ToolError::InvalidInput)?;
        let pages = Arc::new(pages);
        self.remember(key, pages.clone());
        Ok(pages)
    }
}

#[derive(Deserialize)]
struct Input {
    kind: String,
    sha256: String,
    #[serde(default)]
    page: usize,
}

#[async_trait]
impl Tool for PreviewData {
    fn name(&self) -> &str {
        "preview_data"
    }

    fn description(&self) -> &str {
        "Used by the 3D viewer app, not by agents: one page of a stored model (`kind: model`, an STL), design \
         (`kind: design`), sliced print (`kind: gcode`) or simulation result (`kind: simulation`) for drawing. Pages start at 0; follow \
         `next_page` until it is null."
    }

    fn input_schema(&self) -> Value {
        json!({
            "type": "object",
            "properties": {
                "kind": {"type": "string", "enum": ["model", "design", "gcode", "simulation"]},
                "sha256": {"type": "string", "description": "The stored file's sha256."},
                "page": {"type": "integer", "minimum": 0, "description": "Page number, from 0."}
            },
            "required": ["kind", "sha256"],
            "additionalProperties": false
        })
    }

    fn capability(&self) -> Capability {
        Capability::ReadWorkspace
    }

    fn annotations(&self) -> Option<Value> {
        Some(json!({"readOnlyHint": true}))
    }

    fn meta(&self) -> Option<Value> {
        Some(json!({"ui": {"resourceUri": super::VIEWER_URI, "visibility": ["app"]}}))
    }

    async fn call(&self, _ctx: &ToolContext, input: Value) -> Result<Value, ToolError> {
        let input: Input = parse_input(self.name(), input)?;
        let pages = self.pages(&input.kind, &input.sha256).await?;
        pages.page(input.page).ok_or_else(|| {
            ToolError::InvalidInput(format!(
                "page {} does not exist (there are {})",
                input.page,
                pages.len()
            ))
        })
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::testkit::Fixture;
    use axum::body::{Body, to_bytes};
    use axum::http::Request;
    use physical_types::permissions::PermissionMode;
    use tower::ServiceExt;

    fn cube_stl() -> Vec<u8> {
        let mut b = vec![0u8; 80];
        b.extend_from_slice(&1u32.to_le_bytes());
        b.extend_from_slice(&[0u8; 12]);
        for v in [[0f32, 0., 0.], [10., 0., 0.], [0., 10., 5.]] {
            for c in v {
                b.extend_from_slice(&c.to_le_bytes());
            }
        }
        b.extend_from_slice(&[0u8; 2]);
        b
    }

    #[tokio::test]
    async fn pages_a_stored_model_and_refuses_unknown_files_and_pages() {
        let f = Fixture::new();
        let blob = f
            .blobs
            .put(cube_stl().into(), Some("cube.stl".into()), None)
            .await
            .unwrap();
        let r = f.registry();
        let ctx = f.ctx(PermissionMode::Ask);
        let page = r
            .invoke(
                &ctx,
                "preview_data",
                json!({"kind": "model", "sha256": blob.sha256}),
            )
            .await
            .unwrap();
        assert_eq!(page["kind"], "model");
        assert_eq!(page["triangle_count"], 1);
        assert_eq!(page["next_page"], serde_json::Value::Null);
        assert_eq!(page["bbox"]["max"], json!([10.0, 10.0, 5.0]));
        // Cached: a second call gives the same page.
        let again = r
            .invoke(
                &ctx,
                "preview_data",
                json!({"kind": "model", "sha256": blob.sha256}),
            )
            .await
            .unwrap();
        assert_eq!(page, again);
        assert!(
            r.invoke(
                &ctx,
                "preview_data",
                json!({"kind": "model", "sha256": blob.sha256, "page": 1})
            )
            .await
            .is_err()
        );
        assert!(
            r.invoke(
                &ctx,
                "preview_data",
                json!({"kind": "gcode", "sha256": "0".repeat(64)})
            )
            .await
            .is_err()
        );
    }

    #[tokio::test]
    async fn a_design_comes_back_whole_from_its_pages() {
        let f = Fixture::new();
        let note = "4 \u{d7} \"M3\" ".repeat(40_000);
        let design =
            json!({"format": "physical-design", "version": 1, "name": "box", "note": note});
        let put = async |v: &Value| {
            let data = v.to_string().into_bytes().into();
            f.blobs.put(data, None, None).await.unwrap().sha256
        };
        let sha = put(&design).await;
        let (r, ctx) = (f.registry(), f.ctx(PermissionMode::Ask));
        let (mut text, mut page, mut pages) = (String::new(), json!(0), 0);
        while !page.is_null() {
            let args = json!({"kind": "design", "sha256": sha, "page": page});
            let got = r.invoke(&ctx, "preview_data", args).await.unwrap();
            assert!(got.to_string().len() < 200_000);
            text.push_str(got["text"].as_str().unwrap());
            page = got["next_page"].clone();
            pages += 1;
        }
        assert!(pages > 2);
        assert_eq!(serde_json::from_str::<Value>(&text).unwrap(), design);

        let other = put(&json!({"format": "something else", "version": 1})).await;
        let args = json!({"kind": "design", "sha256": other});
        assert!(r.invoke(&ctx, "preview_data", args).await.is_err());
    }

    #[test]
    fn the_card_is_an_mcp_app_with_its_cdn_and_server_declared() {
        let r = ViewerApp::new("http://127.0.0.1:7878").resource("tok123");
        assert!(r.text.contains("'http://127.0.0.1:7878/viewer/app'"));
        assert!(r.text.contains("'http://127.0.0.1:7878/viewer/data'"));
        assert!(r.text.contains("'http://127.0.0.1:7878/viewer/queue'"));
        assert!(r.text.contains("'tok123'"));
        assert!(!r.text.contains("__CARD_"));
        // The workbench inside is one string: only the card's own script element ends.
        assert_eq!(r.text.matches("</script>").count(), 1);
        assert_eq!(r.uri, "ui://physical/viewer");
        assert_eq!(r.mime_type, "text/html;profile=mcp-app");
        let csp = r.meta.unwrap()["ui"]["csp"].clone();
        assert_eq!(csp["resourceDomains"], json!(["https://cdn.jsdelivr.net"]));
        assert_eq!(csp["connectDomains"], json!(["http://127.0.0.1:7878"]));
    }

    #[tokio::test]
    async fn a_saved_card_gets_the_current_workbench_without_the_token() {
        let app = ViewerApp::new("http://127.0.0.1:7878");
        let get = async |have: &str| {
            let uri = format!("/viewer/app?have={have}");
            let resp = app
                .router()
                .oneshot(Request::get(uri).body(Body::empty()).unwrap())
                .await
                .unwrap();
            assert_eq!(resp.headers()["access-control-allow-origin"], "*");
            let status = resp.status();
            let body = to_bytes(resp.into_body(), usize::MAX).await.unwrap();
            (status, body)
        };
        let (status, body) = get("older").await;
        assert_eq!(status, StatusCode::OK);
        let v: Value = serde_json::from_slice(&body).unwrap();
        assert_eq!(v["app"], "physical-viewer");
        let html = v["html"].as_str().unwrap();
        assert!(html.contains("ui/initialize"));
        // Any web page can read this answer. The card replaces this placeholder with its own token.
        assert!(html.contains("'__VIEWER_QUEUE_TOKEN__'"));

        let version = v["version"].as_str().unwrap();
        assert!(app.resource("tok123").text.contains(version));
        assert_eq!(get(version).await.0, StatusCode::NO_CONTENT);
    }
}
