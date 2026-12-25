//! What the queue and a running print look like right now, as `queue_status` and the cards show them.

use chrono::{DateTime, Local, SecondsFormat};
use physical_device::{DeviceLookup, PrinterDevice};
use physical_printing::{PrintError, PrintService};
use physical_types::Ts;
use physical_types::device::PrinterState;
use physical_types::printing::PrintRequest;
use serde_json::{Value, json};
use std::collections::HashMap;
use std::time::Duration;

/// How long to wait for a printer's status before calling it unreachable.
const STATUS_WAIT: Duration = Duration::from_secs(3);

/// A time as this machine's clock reads it, with the offset: `2026-12-11T07:00:00+01:00`.
pub(crate) fn local_time(ts: Ts) -> String {
    DateTime::from_timestamp_millis(ts.0)
        .map(|t| {
            t.with_timezone(&Local)
                .to_rfc3339_opts(SecondsFormat::Secs, false)
        })
        .unwrap_or_default()
}

/// A time with its offset, as `local_time` writes it.
pub(crate) fn parse_time(text: &str) -> Option<Ts> {
    DateTime::parse_from_rfc3339(text.trim())
        .ok()
        .map(|t| Ts(t.timestamp_millis()))
}

/// What the agent sees of a request: the facts, not the blob plumbing.
pub(crate) fn request_view(r: &PrintRequest) -> Value {
    json!({
        "request_id": r.id,
        "title": r.title,
        "state": r.state,
        "device_id": r.device_id,
        "material": r.summary.material,
        "weight_g": r.summary.weight_g,
        "time_s": r.summary.time_s,
        "layers": r.summary.layers,
        "reason": r.reason,
        "time_lapse": r.time_lapse,
    })
}

/// Keep the shared queue order, but count each printer's line separately (1 = next).
pub(crate) fn places(queue: &[PrintRequest]) -> impl Iterator<Item = (&PrintRequest, usize)> {
    let mut count = HashMap::new();
    queue.iter().map(move |r| {
        let n = count.entry(&r.device_id).or_insert(0);
        *n += 1;
        (r, *n)
    })
}

/// `now`, the printers, what is printing, and the queue in print order with scheduled starts.
pub(crate) async fn snapshot(
    printing: &dyn PrintService,
    devices: &dyn DeviceLookup,
) -> Result<Value, PrintError> {
    let view = printing.queue().await?;
    let queue: Vec<Value> = places(&view.queue)
        .map(|(r, position)| {
            let mut v = request_view(r);
            v["position"] = json!(position);
            v["printer_file"] = json!(r.printer_file());
            v["on_printer"] = json!(view.on_printer.contains(&r.id));
            if let Some(s) = view.scheduled.iter().find(|s| s.request_id == r.id) {
                v["scheduled_for"] = json!(local_time(s.at));
            }
            v
        })
        .collect();
    let mut printers = Vec::new();
    for device in devices.list() {
        let info = device.info();
        let state = match tokio::time::timeout(STATUS_WAIT, device.status()).await {
            Ok(Ok(status)) => json!(status.state),
            _ => json!("offline"),
        };
        printers.push(json!({"device_id": info.id, "name": info.name, "state": state}));
    }
    Ok(json!({
        "now": local_time(Ts::now()),
        "printers": printers,
        "printing": view.active.iter().map(request_view).collect::<Vec<_>>(),
        "queue": queue,
    }))
}

/// The job on a printer as its own screen shows it: percentage, layer, time left. `file` is null when there is none.
/// `request` facts and the `viewer`'s layers are there when the server has the file, also for one a person started
/// again on the printer's screen.
pub(crate) async fn print_now(
    printing: &dyn PrintService,
    device: &dyn PrinterDevice,
) -> Result<Value, PrintError> {
    let info = device.info();
    let mut out = json!({
        "viewer": {"kind": "print"},
        "device_id": info.id,
        "printer": info.name,
        "state": "offline",
        "file": null,
        "at": local_time(Ts::now()),
    });
    let Ok(Ok(status)) = tokio::time::timeout(STATUS_WAIT, device.status()).await else {
        return Ok(out);
    };
    let stopped = status.state == PrinterState::Finished && status.job_cancelled;
    out["state"] = if stopped {
        json!("stopped")
    } else {
        json!(status.state)
    };
    let Some(file) = status.job_file.as_deref() else {
        return Ok(out);
    };
    let file = file.rsplit('/').next().unwrap_or(file);
    let request = printing.request_of_file(&info.id, file).await?;
    // Not every printer says how many layers there are; the G-code does.
    let total = status
        .total_layers
        .filter(|t| *t > 0)
        .or_else(|| request.as_ref().map(|r| r.summary.layers));
    let done = status.state == PrinterState::Finished && !stopped;
    let percent = status.progress.map(|p| (p * 100.0).round() as u32);
    out["file"] = json!(file);
    out["percent"] = json!(if done { Some(100) } else { percent });
    out["layer"] = json!(if done { total } else { status.layer });
    out["total_layers"] = json!(total);
    out["remaining_s"] = json!(if done { Some(0) } else { status.remaining_s });
    if let Some(r) = request {
        out["title"] = json!(r.title);
        out["request_id"] = json!(r.id);
        out["request_state"] = json!(r.state);
        out["viewer"] = json!({
            "kind": "print",
            "data_tool": "preview_data",
            "args": {"kind": "gcode", "sha256": r.gcode.sha256},
        });
    }
    Ok(out)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn times_round_trip_with_their_offset() {
        let ts = parse_time("2026-12-11T07:00:00+01:00").unwrap();
        assert_eq!(parse_time(&local_time(ts)), Some(ts));
        assert_eq!(parse_time("2026-12-11T06:00:00Z"), Some(ts));
        assert_eq!(parse_time("7am"), None);
        assert_eq!(
            parse_time("2026-12-11T07:00:00"),
            None,
            "no offset, no guess"
        );
    }
}
