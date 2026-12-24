//! The JSON Schema of everything a client sees, for generating the Swift and TypeScript types
//! (`physical-server print-schema`). Rust types are the source of truth; nothing is written by hand on the client side.

use physical_types::api::v1::*;
use physical_types::api::{Health, VersionsResponse};
use physical_types::event::{Event, StoredEvent};
use physical_types::filament::{Spool, SpoolHistory};
use physical_types::printing::PrintRequest;
use physical_types::{BlobRef, StreamId};
use schemars::JsonSchema;

/// Never serialized: only a way to put every client-facing type into one schema document.
#[derive(JsonSchema)]
#[allow(dead_code)]
struct ApiSchema {
    health: Health,
    versions: VersionsResponse,
    api_error: ApiError,
    stream_message: StreamMessage,
    event: Event,
    stored_event: StoredEvent,
    stream_id: StreamId,
    blob_ref: BlobRef,
    print_request: PrintRequest,
    spool: Spool,
    device_view: DeviceView,
    start_print: StartPrint,
    add_spool: AddSpool,
    set_spool_weight: SetSpoolWeight,
    spool_history: SpoolHistory,
    queue_view: QueueView,
    spool_list: SpoolList,
    device_list: crate::v1::types::DeviceList,
    reorder_queue: crate::v1::types::ReorderQueue,
    load_spool: crate::v1::types::LoadSpool,
}

/// One JSON Schema document (draft-07) whose `definitions` hold every client-facing type.
pub fn api_schema() -> serde_json::Value {
    let schema = schemars::schema_for!(ApiSchema);
    serde_json::to_value(schema).expect("a JSON Schema always serializes")
}
