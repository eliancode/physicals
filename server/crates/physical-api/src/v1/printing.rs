//! Print requests, the shared queue and filament. Person-only calls: no agent tool reaches these routes.
//!
//! The one way a real print starts is `POST /v1/devices/{id}/start-next` with a [`StartPrint`] body that says the
//! bed is clear and the filament is loaded. There is no other start route.

use super::types::*;
use crate::error::{ApiFailure, ApiResult};
use crate::extract::{ApiJson, ApiQuery, OptJson};
use crate::state::AppState;
use axum::Json;
use axum::extract::{Path, State};
use axum::http::StatusCode;
use physical_types::api::v1::{AddSpool, QueueView, SetSpoolWeight, SpoolList, StartPrint};
use physical_types::event::Actor;
use physical_types::filament::{Spool, SpoolHistory};
use physical_types::printing::PrintRequest;
use physical_types::{DeviceId, PrintRequestId, SpoolId};
use std::collections::HashSet;

pub async fn get(
    State(s): State<AppState>,
    Path(id): Path<String>,
) -> ApiResult<Json<PrintRequest>> {
    Ok(Json(s.printing.get(&PrintRequestId::from(id)).await?))
}

pub async fn queue(State(s): State<AppState>) -> ApiResult<Json<QueueView>> {
    Ok(Json(s.printing.queue().await?))
}

pub async fn cancel(
    State(s): State<AppState>,
    Path(id): Path<String>,
) -> ApiResult<Json<PrintRequest>> {
    // This route is the person's: the log records who cancelled.
    Ok(Json(
        s.printing
            .cancel(&PrintRequestId::from(id), Actor::Person)
            .await?,
    ))
}

pub async fn reorder(
    State(s): State<AppState>,
    ApiJson(body): ApiJson<ReorderQueue>,
) -> ApiResult<StatusCode> {
    let mut seen = HashSet::new();
    if !body.order.iter().all(|id| seen.insert(id)) {
        return Err(ApiFailure::unprocessable(
            "duplicate_ids",
            "a request appears twice in the new order",
        ));
    }
    s.printing.reorder(body.order).await?;
    Ok(StatusCode::NO_CONTENT)
}

/// The person arms the next queued print on this printer. Refused unless the body confirms both that the bed is
/// clear and that the filament is loaded; the print manager checks the rest (a free printer, the filed G-code).
pub async fn start_next(
    State(s): State<AppState>,
    Path(id): Path<String>,
    ApiQuery(q): ApiQuery<StartQuery>,
    ApiJson(body): ApiJson<StartPrint>,
) -> ApiResult<Json<PrintRequest>> {
    let device_id = DeviceId::from(id);
    if !(body.bed_clear && body.filament_loaded) {
        return Err(ApiFailure::unprocessable(
            "confirmation_required",
            "a print starts only when both bed_clear and filament_loaded are true",
        ));
    }
    if s.devices.get(&device_id).is_none() {
        return Err(ApiFailure::not_found(format!("device {device_id}")));
    }
    let started = s
        .printing
        .start_next(&device_id, true, true, q.level_bed || body.level_bed)
        .await?;
    Ok(Json(started))
}

pub async fn spools(State(s): State<AppState>) -> ApiResult<Json<SpoolList>> {
    Ok(Json(SpoolList {
        spools: s.printing.spools().await?,
    }))
}

pub async fn add_spool(
    State(s): State<AppState>,
    ApiJson(new): ApiJson<AddSpool>,
) -> ApiResult<(StatusCode, Json<Spool>)> {
    if new.material.trim().is_empty() || new.color.trim().is_empty() {
        return Err(ApiFailure::unprocessable(
            "invalid_spool",
            "a spool needs a material and a color",
        ));
    }
    if !(new.initial_g.is_finite() && new.initial_g > 0.0 && new.initial_g <= 20_000.0) {
        return Err(ApiFailure::unprocessable(
            "invalid_spool",
            "initial_g must be a weight in grams between 0 and 20000",
        ));
    }
    if let Some(d) = new.diameter_mm
        && !(d.is_finite() && d > 0.0 && d <= 5.0)
    {
        return Err(ApiFailure::unprocessable(
            "invalid_spool",
            "diameter_mm must be between 0 and 5",
        ));
    }
    let spool = s.printing.add_spool(new).await?;
    Ok((StatusCode::CREATED, Json(spool)))
}

pub async fn load_spool(
    State(s): State<AppState>,
    Path(id): Path<String>,
    OptJson(body): OptJson<LoadSpool>,
) -> ApiResult<StatusCode> {
    let device_id = body.and_then(|b| b.device_id);
    if let Some(d) = &device_id
        && s.devices.get(d).is_none()
    {
        return Err(ApiFailure::not_found(format!("device {d}")));
    }
    s.printing.load_spool(&SpoolId::from(id), device_id).await?;
    Ok(StatusCode::NO_CONTENT)
}

pub async fn set_spool_weight(
    State(s): State<AppState>,
    Path(id): Path<String>,
    ApiJson(body): ApiJson<SetSpoolWeight>,
) -> ApiResult<Json<Spool>> {
    let spool = s
        .printing
        .set_spool_weight(
            &SpoolId::from(id),
            body.remaining_g,
            body.note,
            Actor::Person,
        )
        .await?;
    Ok(Json(spool))
}

pub async fn spool_history(
    State(s): State<AppState>,
    Path(id): Path<String>,
) -> ApiResult<Json<SpoolHistory>> {
    Ok(Json(s.printing.spool_history(&SpoolId::from(id)).await?))
}

pub async fn remove_spool(
    State(s): State<AppState>,
    Path(id): Path<String>,
) -> ApiResult<StatusCode> {
    s.printing.remove_spool(&SpoolId::from(id)).await?;
    Ok(StatusCode::NO_CONTENT)
}
