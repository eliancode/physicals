//! The cards' door: the viewer app shows a print request or the queue live and lets the person
//! reorder, remove and start with a "bed is clear" button.
//!
//! The app cannot go through the harness for this (T3 Code refuses tool calls once the thread has stopped, which is
//! the normal case when a print ends), so it talks to the server. A click is the person's own statement that the
//! bed is clear, so these routes start prints without a harness prompt. Every request needs the token that the
//! server writes into the viewer app's HTML: a web page cannot read that, and it is never part of a tool result, so
//! the model does not see it. As with the rest of the HTTP API, this guards against mistakes and other web pages,
//! not against a program on this machine that goes looking.

use crate::queue::{parse_time, print_now, request_view, snapshot};
use axum::Router;
use axum::body::Bytes;
use axum::extract::{Query, State};
use axum::http::{HeaderMap, HeaderValue, StatusCode, header};
use axum::response::{IntoResponse, Response};
use axum::routing::{get, post};
use physical_device::DeviceLookup;
use physical_printing::{PrintError, PrintService};
use physical_types::event::Actor;
use physical_types::{DeviceId, PrintRequestId};
use serde::Deserialize;
use serde::de::DeserializeOwned;
use serde_json::{Value, json};
use std::sync::Arc;

#[derive(Clone)]
struct Card {
    printing: Arc<dyn PrintService>,
    devices: Arc<dyn DeviceLookup>,
    token: Arc<str>,
}

/// The routes under `/viewer/queue`. Mount them only when the config lets this server start prints; `token` is the
/// one given to [`crate::ViewerApp::resource`] and must not be empty.
pub fn card_router(
    printing: Arc<dyn PrintService>,
    devices: Arc<dyn DeviceLookup>,
    token: &str,
) -> Router {
    Router::new()
        .route("/viewer/queue", get(read))
        .route("/viewer/queue/print", get(running))
        .route("/viewer/queue/start", post(start).options(preflight))
        .route("/viewer/queue/reorder", post(reorder).options(preflight))
        .route("/viewer/queue/remove", post(remove).options(preflight))
        .route(
            "/viewer/queue/unschedule",
            post(unschedule).options(preflight),
        )
        .with_state(Card {
            printing,
            devices,
            token: token.into(),
        })
}

/// The app's frame is sandboxed, so its origin is `null`; the token is what keeps others out.
fn cors(mut resp: Response) -> Response {
    let h = resp.headers_mut();
    for (name, value) in [
        (header::ACCESS_CONTROL_ALLOW_ORIGIN.as_str(), "*"),
        (header::ACCESS_CONTROL_ALLOW_METHODS.as_str(), "GET, POST"),
        (
            header::ACCESS_CONTROL_ALLOW_HEADERS.as_str(),
            "content-type",
        ),
        ("access-control-allow-private-network", "true"),
    ] {
        h.insert(
            header::HeaderName::from_static(name),
            HeaderValue::from_static(value),
        );
    }
    resp
}

fn reply(status: StatusCode, body: Value) -> Response {
    cors(
        (
            status,
            [(header::CONTENT_TYPE, "application/json")],
            body.to_string(),
        )
            .into_response(),
    )
}

fn refuse(status: StatusCode, why: impl Into<String>) -> Response {
    reply(status, json!({"error": why.into()}))
}

fn print_refusal(e: PrintError) -> Response {
    match e {
        PrintError::Refused(why) => refuse(StatusCode::CONFLICT, why),
        PrintError::NotFound(what) => refuse(StatusCode::NOT_FOUND, format!("not found: {what}")),
        PrintError::Other(msg) => refuse(StatusCode::INTERNAL_SERVER_ERROR, msg),
    }
}

async fn preflight() -> Response {
    cors(StatusCode::NO_CONTENT.into_response())
}

#[derive(Deserialize)]
struct Token {
    #[serde(default)]
    token: String,
    /// The request a print card shows: every answer then carries its state, also after it has left the queue.
    #[serde(default)]
    request_id: Option<String>,
}

impl Card {
    async fn queue(&self, request_id: Option<&str>) -> Response {
        let mut v = match snapshot(self.printing.as_ref(), self.devices.as_ref()).await {
            Ok(v) => v,
            Err(e) => return print_refusal(e),
        };
        if let Some(id) = request_id {
            match self.printing.get(&PrintRequestId::from(id)).await {
                Ok(r) => v["request"] = request_view(&r),
                Err(e) => return print_refusal(e),
            }
        }
        reply(StatusCode::OK, v)
    }

    /// A JSON body that carries the token. `Content-Type` is required so a web page has to ask first.
    #[allow(clippy::result_large_err)]
    fn body<T: DeserializeOwned>(&self, headers: &HeaderMap, body: &[u8]) -> Result<T, Response> {
        let is_json = headers
            .get(header::CONTENT_TYPE)
            .and_then(|v| v.to_str().ok())
            .and_then(|v| v.split(';').next())
            .is_some_and(|v| v.trim().eq_ignore_ascii_case("application/json"));
        if !is_json {
            return Err(refuse(
                StatusCode::UNSUPPORTED_MEDIA_TYPE,
                "send application/json",
            ));
        }
        let bad = || refuse(StatusCode::BAD_REQUEST, "unreadable request");
        let token: Token = serde_json::from_slice(body).map_err(|_| bad())?;
        if token.token != *self.token {
            return Err(refuse(
                StatusCode::FORBIDDEN,
                "this card is out of date; ask the agent to show the queue again",
            ));
        }
        serde_json::from_slice(body).map_err(|_| bad())
    }
}

async fn read(State(card): State<Card>, Query(q): Query<Token>) -> Response {
    if q.token != *card.token {
        return refuse(StatusCode::FORBIDDEN, "this card is out of date");
    }
    card.queue(q.request_id.as_deref()).await
}

#[derive(Deserialize)]
struct Running {
    #[serde(default)]
    token: String,
    device_id: String,
    /// The request the card shows: the answer then says where it stands, also after the printer has let go of it.
    #[serde(default)]
    request_id: Option<String>,
}

/// What a printer is printing, for the live print card.
async fn running(State(card): State<Card>, Query(q): Query<Running>) -> Response {
    if q.token != *card.token {
        return refuse(StatusCode::FORBIDDEN, "this card is out of date");
    }
    let Some(device) = card.devices.get(&DeviceId::from(q.device_id.as_str())) else {
        return refuse(StatusCode::NOT_FOUND, "no such printer");
    };
    let mut v = match print_now(card.printing.as_ref(), device.as_ref()).await {
        Ok(v) => v,
        Err(e) => return print_refusal(e),
    };
    if let Some(id) = q.request_id {
        match card.printing.get(&PrintRequestId::from(id.as_str())).await {
            Ok(r) => v["request_state"] = json!(r.state),
            Err(e) => return print_refusal(e),
        }
    }
    reply(StatusCode::OK, v)
}

#[derive(Deserialize)]
struct Start {
    request_id: String,
    bed_clear: bool,
    filament_loaded: bool,
    #[serde(default)]
    not_before: Option<String>,
}

/// The person pressed "bed is clear": start the request now, or at `not_before`. Answers with the queue.
async fn start(State(card): State<Card>, headers: HeaderMap, body: Bytes) -> Response {
    let input: Start = match card.body(&headers, &body) {
        Ok(v) => v,
        Err(refused) => return refused,
    };
    let id = PrintRequestId::from(input.request_id.as_str());
    let at = match input.not_before.as_deref().map(parse_time) {
        Some(None) => return refuse(StatusCode::BAD_REQUEST, "unreadable time"),
        at => at.flatten(),
    };
    let done = match at {
        None => card
            .printing
            .start_request(&id, input.bed_clear, input.filament_loaded, false)
            .await
            .map(|_| ()),
        Some(at) => card
            .printing
            .schedule_start(&id, at, input.bed_clear, input.filament_loaded, false)
            .await
            .map(|_| ()),
    };
    match done {
        Ok(()) => card.queue(Some(&input.request_id)).await,
        Err(e) => print_refusal(e),
    }
}

#[derive(Deserialize)]
struct Reorder {
    order: Vec<String>,
}

/// The person moved a print in the queue. Answers with the queue.
async fn reorder(State(card): State<Card>, headers: HeaderMap, body: Bytes) -> Response {
    let input: Reorder = match card.body(&headers, &body) {
        Ok(v) => v,
        Err(refused) => return refused,
    };
    let order = input
        .order
        .iter()
        .map(|id| PrintRequestId::from(id.as_str()))
        .collect();
    match card.printing.reorder(order).await {
        Ok(()) => card.queue(None).await,
        // The only refusal: the card's list is no longer the queue.
        Err(PrintError::Refused(_)) => refuse(
            StatusCode::CONFLICT,
            "The queue changed in the meantime. Try again.",
        ),
        Err(e) => print_refusal(e),
    }
}

#[derive(Deserialize)]
struct Remove {
    request_id: String,
}

/// The person took a waiting print out of the queue. One that has started meanwhile is refused, not stopped.
async fn remove(State(card): State<Card>, headers: HeaderMap, body: Bytes) -> Response {
    let input: Remove = match card.body(&headers, &body) {
        Ok(v) => v,
        Err(refused) => return refused,
    };
    let id = PrintRequestId::from(input.request_id.as_str());
    match card.printing.remove_from_queue(&id, Actor::Person).await {
        Ok(_) => card.queue(Some(&input.request_id)).await,
        Err(PrintError::Refused(_)) => refuse(
            StatusCode::CONFLICT,
            "This print is no longer waiting in the queue.",
        ),
        Err(e) => print_refusal(e),
    }
}

#[derive(Deserialize)]
struct Unschedule {
    device_id: String,
    #[serde(default)]
    request_id: Option<String>,
}

async fn unschedule(State(card): State<Card>, headers: HeaderMap, body: Bytes) -> Response {
    let input: Unschedule = match card.body(&headers, &body) {
        Ok(v) => v,
        Err(refused) => return refused,
    };
    let device = DeviceId::from(input.device_id.as_str());
    match card
        .printing
        .unschedule_start(&device, crate::UNSCHEDULED_BY_PERSON)
        .await
    {
        Ok(_) => card.queue(input.request_id.as_deref()).await,
        Err(e) => print_refusal(e),
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::testkit::*;
    use axum::body::Body;
    use axum::http::Request;
    use physical_types::printing::PrintRequestState;
    use tower::ServiceExt;

    fn router(f: &Fixture) -> Router {
        let deps = f.deps();
        card_router(deps.printing, deps.devices, "secret")
    }

    fn post(path: &str, content_type: &str, body: Value) -> Request<Body> {
        Request::post(path)
            .header("content-type", content_type)
            .body(Body::from(body.to_string()))
            .unwrap()
    }

    fn click(id: &PrintRequestId, token: &str) -> Value {
        json!({"token": token, "request_id": id.to_string(), "bed_clear": true, "filament_loaded": true})
    }

    #[tokio::test]
    async fn a_click_with_the_token_starts_the_print() {
        let f = Fixture::new();
        let id = f.put_request("dev_one", PrintRequestState::Queued);
        let resp = router(&f)
            .oneshot(post(
                "/viewer/queue/start",
                "application/json",
                click(&id, "secret"),
            ))
            .await
            .unwrap();
        assert_eq!(resp.status(), StatusCode::OK);
        assert_eq!(resp.headers()["access-control-allow-origin"], "*");
        assert_eq!(f.printing.state_of(&id), Some(PrintRequestState::Running));
    }

    #[tokio::test]
    async fn a_click_with_a_time_schedules_instead() {
        let f = Fixture::new();
        let id = f.put_request("dev_one", PrintRequestState::Queued);
        let mut body = click(&id, "secret");
        body["not_before"] = json!("2999-01-01T07:00:00+01:00");
        let resp = router(&f)
            .oneshot(post("/viewer/queue/start", "application/json", body))
            .await
            .unwrap();
        assert_eq!(resp.status(), StatusCode::OK);
        assert_eq!(f.printing.state_of(&id), Some(PrintRequestState::Queued));
        assert_eq!(f.printing.scheduled.lock().unwrap().len(), 1);
    }

    #[tokio::test]
    async fn moving_a_print_reorders_the_queue_only_with_the_token() {
        let f = Fixture::new();
        let a = f.put_request("dev_one", PrintRequestState::Queued);
        let b = f.put_request("dev_one", PrintRequestState::Queued);
        let order = [b.to_string(), a.to_string()];
        for (token, status) in [("no", StatusCode::FORBIDDEN), ("secret", StatusCode::OK)] {
            let resp = router(&f)
                .oneshot(post(
                    "/viewer/queue/reorder",
                    "application/json",
                    json!({"token": token, "order": order}),
                ))
                .await
                .unwrap();
            assert_eq!(resp.status(), status);
        }
        assert_eq!(f.printing.called(), vec!["reorder".to_string()]);
    }

    #[tokio::test]
    async fn the_person_removes_a_waiting_print_only_with_the_token_and_never_a_running_one() {
        let f = Fixture::new();
        let queued = f.put_request("dev_one", PrintRequestState::Queued);
        let running = f.put_request("dev_one", PrintRequestState::Running);
        for (id, token, status) in [
            (&queued, "no", StatusCode::FORBIDDEN),
            (&queued, "secret", StatusCode::OK),
            (&running, "secret", StatusCode::CONFLICT),
        ] {
            let body = json!({"token": token, "request_id": id.to_string()});
            let resp = router(&f)
                .oneshot(post("/viewer/queue/remove", "application/json", body))
                .await
                .unwrap();
            assert_eq!(resp.status(), status);
        }
        let state = |id| f.printing.state_of(id);
        assert_eq!(state(&queued), Some(PrintRequestState::Cancelled));
        assert_eq!(state(&running), Some(PrintRequestState::Running));
    }

    #[tokio::test]
    async fn the_live_print_card_reads_one_printer_only_with_the_token() {
        let f = Fixture::new();
        let id = f.put_request("dev_one", PrintRequestState::Done);
        for (query, status) in [
            ("token=no&device_id=dev_one", StatusCode::FORBIDDEN),
            ("token=secret&device_id=dev_two", StatusCode::NOT_FOUND),
            ("token=secret&device_id=dev_one", StatusCode::OK),
        ] {
            let uri = format!("/viewer/queue/print?{query}&request_id={id}");
            let resp = router(&f)
                .oneshot(Request::get(uri).body(Body::empty()).unwrap())
                .await
                .unwrap();
            assert_eq!(resp.status(), status);
            if status == StatusCode::OK {
                let body = axum::body::to_bytes(resp.into_body(), 1 << 20)
                    .await
                    .unwrap();
                let v: Value = serde_json::from_slice(&body).unwrap();
                assert_eq!(v["state"], "idle");
                assert_eq!(v["file"], Value::Null);
                assert_eq!(v["request_state"], "done");
            }
        }
    }

    #[tokio::test]
    async fn nothing_happens_without_the_token_or_a_json_content_type() {
        let f = Fixture::new();
        let id = f.put_request("dev_one", PrintRequestState::Queued);
        for (request, status) in [
            (
                post("/viewer/queue/start", "application/json", click(&id, "no")),
                StatusCode::FORBIDDEN,
            ),
            (
                post("/viewer/queue/start", "text/plain", click(&id, "secret")),
                StatusCode::UNSUPPORTED_MEDIA_TYPE,
            ),
            (
                post(
                    "/viewer/queue/start",
                    "application/json-evil",
                    click(&id, "secret"),
                ),
                StatusCode::UNSUPPORTED_MEDIA_TYPE,
            ),
            (
                Request::get("/viewer/queue?token=no")
                    .body(Body::empty())
                    .unwrap(),
                StatusCode::FORBIDDEN,
            ),
        ] {
            let resp = router(&f).oneshot(request).await.unwrap();
            assert_eq!(resp.status(), status);
        }
        assert!(f.printing.called().is_empty());
    }
}
