use super::*;
use axum::http::Method;
use bytes::Bytes;
use physical_store::{BlobStore, EventStore};
use physical_types::device::PrinterState;
use physical_types::event::Event;
use physical_types::{DeviceId, StreamId};
use serde_json::json;

// ---- health and versions --------------------------------------------------------------------------------------

#[tokio::test]
async fn health_reports_the_server() {
    let h = Harness::new();
    h.fakes
        .events
        .append(
            &StreamId::Server,
            vec![Event::ServerStarted {
                version: "x".into(),
            }],
        )
        .await
        .unwrap();
    h.fakes
        .printing
        .seed_request(&DeviceId::from("printer1"), "bracket", blob_ref(&h).await);
    let r = h.get("/health").await;
    assert_eq!(r.status, StatusCode::OK);
    let v = r.json();
    assert_eq!(v["ok"], true);
    assert_eq!(v["server_version"], "9.9.9-test");
    assert_eq!(v["event_seq"], 1);
    assert_eq!(v["print_requests_waiting"], 1);
    assert_eq!(v["devices"][0]["device_id"], "printer1");
    assert_eq!(v["devices"][0]["reachable"], true);
    assert!(v["disk_free_bytes"].as_u64().is_some());
}

#[tokio::test]
async fn health_warns_about_an_unreachable_device_but_stays_ok() {
    let h = Harness::new();
    h.fakes.printer.set_state(PrinterState::Offline, None);
    let v = h.get("/health").await.json();
    assert_eq!(v["ok"], true);
    assert_eq!(v["devices"][0]["reachable"], false);
    let warnings = v["warnings"].as_array().unwrap();
    assert!(
        warnings
            .iter()
            .any(|w| w.as_str().unwrap().contains("Demo printer"))
    );
}

#[tokio::test]
async fn health_includes_warnings_from_the_health_hook() {
    let fakes = Fakes::new(FakeEventStore::default());
    let state = fakes
        .state(std::env::temp_dir(), "1.0.0")
        .with_health_warnings(std::sync::Arc::new(|| {
            vec!["the data folder is almost full".to_string()]
        }));
    let h = Harness {
        app: crate::router(state.clone()),
        state,
        fakes,
    };
    let v = h.get("/health").await.json();
    assert!(
        v["warnings"]
            .as_array()
            .unwrap()
            .contains(&json!("the data folder is almost full"))
    );
}

#[tokio::test]
async fn health_is_503_when_the_event_log_fails() {
    use physical_store::{EventStore, StoreError};
    use physical_types::event::StoredEvent;
    struct Broken;
    #[async_trait::async_trait]
    impl EventStore for Broken {
        async fn append(
            &self,
            _: &StreamId,
            _: Vec<Event>,
        ) -> physical_store::Result<Vec<StoredEvent>> {
            Err(StoreError::Other("disk /secret/path is on fire".into()))
        }
        async fn read_stream(
            &self,
            _: &StreamId,
            _: i64,
        ) -> physical_store::Result<Vec<StoredEvent>> {
            Err(StoreError::Other("x".into()))
        }
        async fn read_all(&self, _: i64, _: usize) -> physical_store::Result<Vec<StoredEvent>> {
            Err(StoreError::Other("x".into()))
        }
        async fn head_seq(&self) -> physical_store::Result<i64> {
            Err(StoreError::Other("disk /secret/path is on fire".into()))
        }
        fn subscribe(&self) -> tokio::sync::broadcast::Receiver<StoredEvent> {
            tokio::sync::broadcast::channel(1).1
        }
    }
    let fakes = Fakes::new(FakeEventStore::default());
    let mut state = fakes.state(std::env::temp_dir(), "1");
    state.events = std::sync::Arc::new(Broken);
    let h = Harness {
        app: crate::router(state.clone()),
        state,
        fakes,
    };
    let r = h.get("/health").await;
    assert_eq!(r.status, StatusCode::SERVICE_UNAVAILABLE);
    assert_eq!(r.json()["ok"], false);
    assert!(
        !String::from_utf8_lossy(&r.bytes).contains("secret"),
        "internals leaked"
    );
}

#[tokio::test]
async fn versions_lists_v1() {
    let h = Harness::new();
    let v = h.get("/api/versions").await.json();
    assert_eq!(v["supported"], json!(["v1"]));
    assert_eq!(v["server_version"], "9.9.9-test");
}

#[tokio::test]
async fn unknown_routes_and_versions_get_json_errors() {
    let h = Harness::new();
    h.get("/nope")
        .await
        .assert_error(StatusCode::NOT_FOUND, "not_found");
    h.get("/v1/nope")
        .await
        .assert_error(StatusCode::NOT_FOUND, "not_found");
    h.get("/v2/devices")
        .await
        .assert_error(StatusCode::NOT_FOUND, "unsupported_version");
    h.call(Method::DELETE, "/v1/devices", None)
        .await
        .assert_error(StatusCode::METHOD_NOT_ALLOWED, "method_not_allowed");
}

// ---- devices --------------------------------------------------------------------------------------------------

#[tokio::test]
async fn devices_list_and_status() {
    let h = Harness::new();
    let v = h.get("/v1/devices").await.json();
    assert_eq!(v["devices"][0]["info"]["id"], "printer1");
    assert_eq!(v["devices"][0]["status"]["state"], "idle");
    h.fakes.printer.set_state(PrinterState::Printing, Some(0.5));
    let s = h.get("/v1/devices/printer1/status").await.json();
    assert_eq!(s["state"], "printing");
    assert_eq!(s["progress"], 0.5);
    h.get("/v1/devices/nope/status")
        .await
        .assert_error(StatusCode::NOT_FOUND, "not_found");
}

// ---- printing -------------------------------------------------------------------------------------------------

async fn blob_ref(h: &Harness) -> physical_types::BlobRef {
    h.fakes
        .blobs
        .put(
            Bytes::from_static(b"G28\nG1 X1 Y1\n"),
            Some("part.gcode".into()),
            None,
        )
        .await
        .unwrap()
}

async fn seeded(h: &Harness) -> String {
    let gcode = blob_ref(h).await;
    h.fakes
        .printing
        .seed_request(&DeviceId::from("printer1"), "bracket", gcode)
        .id
        .to_string()
}

#[tokio::test]
async fn print_request_queue_flow() {
    let h = Harness::new();
    let a = seeded(&h).await;
    let b = seeded(&h).await;
    let c = seeded(&h).await;

    let q = h.get("/v1/queue").await.json();
    assert_eq!(q["queue"].as_array().unwrap().len(), 3);
    assert_eq!(q["queue"][0]["id"], a.as_str());
    assert_eq!(
        h.get(&format!("/v1/print-requests/{a}")).await.json()["state"],
        "queued"
    );

    let r = h
        .call(
            Method::POST,
            &format!("/v1/print-requests/{c}/cancel"),
            None,
        )
        .await;
    assert_eq!(r.json()["state"], "cancelled");

    // reorder
    let r = h.post("/v1/queue/reorder", json!({"order": [b, a]})).await;
    assert_eq!(r.status, StatusCode::NO_CONTENT);
    assert_eq!(
        h.get("/v1/queue").await.json()["queue"][0]["id"],
        b.as_str()
    );
    h.post("/v1/queue/reorder", json!({"order": [b]}))
        .await
        .assert_error(StatusCode::CONFLICT, "refused");
    h.post("/v1/queue/reorder", json!({"order": [b, b]}))
        .await
        .assert_error(StatusCode::UNPROCESSABLE_ENTITY, "duplicate_ids");

    // cancel
    let r = h
        .call(
            Method::POST,
            &format!("/v1/print-requests/{b}/cancel"),
            None,
        )
        .await;
    assert_eq!(r.json()["state"], "cancelled");
    h.get("/v1/print-requests/preq_nope")
        .await
        .assert_error(StatusCode::NOT_FOUND, "not_found");
    h.call(Method::POST, "/v1/print-requests/preq_nope/cancel", None)
        .await
        .assert_error(StatusCode::NOT_FOUND, "not_found");
}

#[tokio::test]
async fn start_next_needs_both_confirmations() {
    let h = Harness::new();
    seeded(&h).await;
    let uri = "/v1/devices/printer1/start-next";

    // no body, wrong shape, one or both false: refused before the print manager is reached
    let none = h.call(Method::POST, uri, None).await;
    assert!(none.status.is_client_error());
    h.post(uri, json!({}))
        .await
        .assert_error(StatusCode::UNPROCESSABLE_ENTITY, "invalid_body");
    h.post(uri, json!({"bed_clear": true, "filament_loaded": false}))
        .await
        .assert_error(StatusCode::UNPROCESSABLE_ENTITY, "confirmation_required");
    h.post(uri, json!({"bed_clear": false, "filament_loaded": true}))
        .await
        .assert_error(StatusCode::UNPROCESSABLE_ENTITY, "confirmation_required");
    h.post(uri, json!({"bed_clear": false, "filament_loaded": false}))
        .await
        .assert_error(StatusCode::UNPROCESSABLE_ENTITY, "confirmation_required");
    h.post(
        "/v1/devices/nope/start-next",
        json!({"bed_clear": true, "filament_loaded": true}),
    )
    .await
    .assert_error(StatusCode::NOT_FOUND, "not_found");
    assert_eq!(h.fakes.printing.start_calls(), 0);

    let r = h
        .post(uri, json!({"bed_clear": true, "filament_loaded": true}))
        .await;
    assert_eq!(r.status, StatusCode::OK);
    assert_eq!(r.json()["state"], "running");
    assert_eq!(h.fakes.printing.start_calls(), 1);
    assert_eq!(
        h.fakes.printing.last_start(),
        Some((DeviceId::from("printer1"), true, true, false))
    );

    // nothing left in the queue: the manager's refusal is a 409
    h.post(
        &format!("{uri}?level_bed=true"),
        json!({"bed_clear": true, "filament_loaded": true}),
    )
    .await
    .assert_error(StatusCode::CONFLICT, "refused");
    assert!(h.fakes.printing.last_start().unwrap().3);

    // `level_bed` in the JSON body is also honored
    h.post(
        uri,
        json!({"bed_clear": true, "filament_loaded": true, "level_bed": true}),
    )
    .await
    .assert_error(StatusCode::CONFLICT, "refused");
    assert!(h.fakes.printing.last_start().unwrap().3);
}

#[tokio::test]
async fn no_other_route_starts_a_print() {
    let h = Harness::new();
    let a = seeded(&h).await;
    // Every documented route with the request body a client could send, plus guesses at a start route.
    let routes = [
        "/v1/devices",
        "/v1/devices/printer1/status",
        "/v1/queue",
        "/v1/queue/reorder",
        "/v1/spools",
        "/v1/stream",
    ];
    let guesses = [
        format!("/v1/print-requests/{a}/start"),
        format!("/v1/print-requests/{a}/arm"),
        format!("/v1/print-requests/{a}/run"),
        format!("/v1/print-requests/{a}/approve"),
        "/v1/devices/printer1/start".to_string(),
        "/v1/devices/printer1/print".to_string(),
        "/v1/devices/printer1/arm".to_string(),
        "/v1/devices/printer1/start-next/".to_string(),
        "/v1/queue/start".to_string(),
        "/v1/queue/start-next".to_string(),
        "/v1/start-next".to_string(),
        "/v1/print".to_string(),
        "/v1/devices/printer1".to_string(),
    ];
    let bodies = [
        None,
        Some(json!({})),
        Some(json!({"bed_clear": true, "filament_loaded": true})),
    ];
    for uri in routes.iter().map(|s| s.to_string()).chain(guesses.clone()) {
        for method in [
            Method::POST,
            Method::PUT,
            Method::PATCH,
            Method::GET,
            Method::DELETE,
        ] {
            for body in &bodies {
                h.call(method.clone(), &uri, body.clone()).await;
            }
        }
    }
    for uri in guesses {
        for body in &bodies {
            let r = h.call(Method::POST, &uri, body.clone()).await;
            assert!(
                r.status == StatusCode::NOT_FOUND || r.status == StatusCode::METHOD_NOT_ALLOWED,
                "{uri} -> {}",
                r.status
            );
        }
    }
    assert_eq!(
        h.fakes.printing.start_calls(),
        0,
        "something started a print"
    );
    // cancelling never starts a print either
    h.call(
        Method::POST,
        &format!("/v1/print-requests/{a}/cancel"),
        None,
    )
    .await;
    assert_eq!(h.fakes.printing.start_calls(), 0);
}

// ---- spools ---------------------------------------------------------------------------------------------------

#[tokio::test]
async fn spools_add_load_delete() {
    let h = Harness::new();
    let r = h
        .post("/v1/spools", json!({"material": "PLA", "color": "white", "brand": null, "diameter_mm": null, "initial_g": 1000.0}))
        .await;
    assert_eq!(r.status, StatusCode::CREATED);
    let id = r.json()["id"].as_str().unwrap().to_string();
    assert_eq!(
        h.get("/v1/spools").await.json()["spools"]
            .as_array()
            .unwrap()
            .len(),
        1
    );

    for bad in [
        json!({"material": "", "color": "white", "brand": null, "diameter_mm": null, "initial_g": 100.0}),
        json!({"material": "PLA", "color": "white", "brand": null, "diameter_mm": null, "initial_g": 0.0}),
        json!({"material": "PLA", "color": "white", "brand": null, "diameter_mm": 17.5, "initial_g": 100.0}),
    ] {
        h.post("/v1/spools", bad)
            .await
            .assert_error(StatusCode::UNPROCESSABLE_ENTITY, "invalid_spool");
    }

    let load = format!("/v1/spools/{id}/load");
    h.post(&load, json!({"device_id": "nope"}))
        .await
        .assert_error(StatusCode::NOT_FOUND, "not_found");
    assert_eq!(
        h.post(&load, json!({"device_id": "printer1"})).await.status,
        StatusCode::NO_CONTENT
    );
    assert_eq!(
        h.get("/v1/spools").await.json()["spools"][0]["loaded_in"],
        "printer1"
    );
    // unloading takes no body
    assert_eq!(
        h.call(Method::POST, &load, None).await.status,
        StatusCode::NO_CONTENT
    );
    assert!(h.get("/v1/spools").await.json()["spools"][0]["loaded_in"].is_null());

    let weight = format!("/v1/spools/{id}/weight");
    let r = h.post(&weight, json!({"remaining_g": 640.0})).await;
    assert_eq!(r.status, StatusCode::OK);
    assert_eq!(r.json()["remaining_g"], 640.0);
    h.post(&weight, json!({"remaining_g": 1200.0}))
        .await
        .assert_error(StatusCode::CONFLICT, "refused");
    let r = h.get(&format!("/v1/spools/{id}/history")).await;
    assert_eq!(r.json()["recalculated_g"], 640.0);
    h.get("/v1/spools/nope/history")
        .await
        .assert_error(StatusCode::NOT_FOUND, "not_found");

    assert_eq!(
        h.call(Method::DELETE, &format!("/v1/spools/{id}"), None)
            .await
            .status,
        StatusCode::NO_CONTENT
    );
    h.call(Method::DELETE, &format!("/v1/spools/{id}"), None)
        .await
        .assert_error(StatusCode::NOT_FOUND, "not_found");
}

// ---- blobs ----------------------------------------------------------------------------------------------------

#[tokio::test]
async fn blobs_are_served_immutably_with_a_content_type() {
    let h = Harness::new();
    let step = h
        .fakes
        .blobs
        .put(Bytes::from_static(b"ISO-10303-21;\nHEADER;"), None, None)
        .await
        .unwrap();
    let r = h.get(&format!("/v1/blobs/{}", step.sha256)).await;
    assert_eq!(r.status, StatusCode::OK);
    assert_eq!(r.headers[header::CONTENT_TYPE], "model/step");
    assert_eq!(
        r.headers[header::CACHE_CONTROL],
        "public, max-age=31536000, immutable"
    );
    assert_eq!(r.headers[header::X_CONTENT_TYPE_OPTIONS], "nosniff");
    assert_eq!(&r.bytes[..], b"ISO-10303-21;\nHEADER;");

    let etag = r.headers[header::ETAG].to_str().unwrap().to_string();
    let again = Request::get(format!("/v1/blobs/{}", step.sha256))
        .header(header::IF_NONE_MATCH, etag)
        .body(Body::empty())
        .unwrap();
    let r = h.raw(again).await;
    assert_eq!(r.status, StatusCode::NOT_MODIFIED);
    assert!(r.bytes.is_empty());

    let g = blob_ref(&h).await;
    assert_eq!(
        h.get(&format!("/v1/blobs/{}", g.sha256)).await.headers[header::CONTENT_TYPE],
        "text/x.gcode"
    );
    let html = h
        .fakes
        .blobs
        .put(Bytes::from_static(b"<html><script>x</script>"), None, None)
        .await
        .unwrap();
    assert_eq!(
        h.get(&format!("/v1/blobs/{}", html.sha256)).await.headers[header::CONTENT_TYPE],
        "application/octet-stream"
    );

    h.get(&format!("/v1/blobs/{}", "0".repeat(64)))
        .await
        .assert_error(StatusCode::NOT_FOUND, "not_found");
    h.get("/v1/blobs/..%2F..%2Fetc%2Fpasswd")
        .await
        .assert_error(StatusCode::BAD_REQUEST, "invalid_blob_id");
    h.get("/v1/blobs/ABC")
        .await
        .assert_error(StatusCode::BAD_REQUEST, "invalid_blob_id");
}

#[test]
fn schema_covers_the_client_types() {
    let v = crate::schema::api_schema();
    let defs = v["definitions"].as_object().unwrap();
    for name in [
        "Health",
        "StreamMessage",
        "StoredEvent",
        "StartPrint",
        "ApiError",
        "PrintRequest",
        "ReorderQueue",
    ] {
        assert!(defs.contains_key(name), "missing {name}");
    }
}
