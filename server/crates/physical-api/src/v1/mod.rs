//! API version 1. A `v2` module sits beside this one and gets nested at `/v2`; both read the same stored data,
//! so a new version never touches the event log (the "no migrations" rule).

mod blobs;
mod devices;
mod printing;
pub mod stream;
pub mod types;

use crate::state::AppState;
use axum::Router;
use axum::routing::{delete, get, post};

pub fn router() -> Router<AppState> {
    Router::new()
        // devices
        .route("/devices", get(devices::list))
        .route("/devices/{id}/status", get(devices::status))
        // printing (the person's calls)
        .route("/devices/{id}/start-next", post(printing::start_next))
        .route("/print-requests/{id}", get(printing::get))
        .route("/print-requests/{id}/cancel", post(printing::cancel))
        .route("/queue", get(printing::queue))
        .route("/queue/reorder", post(printing::reorder))
        // filament
        .route("/spools", get(printing::spools).post(printing::add_spool))
        .route("/spools/{id}/load", post(printing::load_spool))
        .route("/spools/{id}/weight", post(printing::set_spool_weight))
        .route("/spools/{id}/history", get(printing::spool_history))
        .route("/spools/{id}", delete(printing::remove_spool))
        // files and live updates
        .route("/blobs/{sha256}", get(blobs::get))
        .route("/stream", get(stream::stream))
}
