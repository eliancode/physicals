//! The CC2's numbers: method ids, machine and sub-status codes, error codes, and the mapping of a `1002` status
//! reply onto the device standard's [`PrinterState`].
//!
//! The tables come from the old harness's `printer.py` (git history). Machine status codes and the sub-status
//! codes seen during a print were read off a real CC2 (fw 02.01.01.13, 2026-11-27); a code that is not listed
//! maps to a conservative state (`Busy`, or `Printing` inside a job) and keeps its number in the message, so an
//! unknown code is visible and never silently "idle".

use physical_types::DeviceId;
use physical_types::device::{DeviceStatus, PrinterState};
use serde_json::Value;

pub(crate) const M_STATUS: u32 = 1002;
pub(crate) const M_FILE_DETAIL: u32 = 1046;
pub(crate) const M_START: u32 = 1020;
pub(crate) const M_PAUSE: u32 = 1021;
pub(crate) const M_STOP: u32 = 1022;
pub(crate) const M_RESUME: u32 = 1023;
/// Turn the camera's stream on port 8080 on or off.
pub(crate) const M_CAMERA_STREAM: u32 = 1042;
/// The printer's print history, with the state of each time-lapse.
pub(crate) const M_HISTORY: u32 = 1036;
/// Make the video of a recorded time-lapse.
pub(crate) const M_RENDER_TIME_LAPSE: u32 = 1051;
/// Machine status while it makes that video.
pub(crate) const COMPOSING: i64 = 12;
const STOPPED: i64 = 2504;

/// Machine status (`machine_status.status`): the state and a short label for it.
pub(crate) fn machine_status(code: i64) -> (PrinterState, &'static str) {
    use PrinterState::*;
    match code {
        0 => (Busy, "initializing"),
        1 => (Idle, "idle"),
        2 => (Printing, "printing"),
        3 | 4 => (Busy, "filament operating"),
        5 => (Preparing, "auto leveling"),
        6 => (Busy, "PID calibrating"),
        7 => (Busy, "resonance testing"),
        8 => (Busy, "self check"),
        9 => (Busy, "updating"),
        10 => (Preparing, "homing"),
        // Staging a queued file transfers it without starting a job.
        11 => (Busy, "transferring a file"),
        COMPOSING => (Busy, "composing the timelapse video"),
        13 => (Busy, "extruder operating"),
        14 => (Error, "emergency stop"),
        15 => (Busy, "power loss recovery"),
        _ => (Busy, "unknown machine status"),
    }
}

/// Sub-status while the machine status is `printing` (2): the state and a label. `None` for a code we do not know.
pub(crate) fn print_sub_status(code: i64) -> Option<(PrinterState, &'static str)> {
    use PrinterState::*;
    Some(match code {
        1045 | 1096 | 1405 | 1906 => (Preparing, "preheating"),
        2801 => (Preparing, "homing"),
        2901 => (Preparing, "leveling"),
        // "resuming" heats back up before it prints again.
        2401 => (Preparing, "resuming"),
        2075 | 2402 | 2802 | 2902 => (Printing, "printing"),
        2077 => (Finished, "complete"),
        2501 => (Printing, "pausing"),
        2502 | 2505 => (Paused, "paused"),
        2503 => (Busy, "stopping"),
        STOPPED => (Finished, "stopped"),
        _ => return None,
    })
}

/// Error codes in a reply's `error_code` (and the numbers in `exception_status`).
pub(crate) fn error_text(code: i64) -> &'static str {
    match code {
        109 => "filament runout",
        1000 => "access code rejected",
        1001 => "unknown method",
        1003 => "invalid parameter",
        1004 => "file write failed",
        1009 => "printer busy",
        1010 => "not printing",
        1019 => "could not make the time-lapse video",
        1020 => "no such time-lapse",
        1021 => "print file not found",
        1026 => "no bed mesh: run auto leveling",
        9000 => "upload offset mismatch",
        9001 => "file open failed",
        9002 => "file write error",
        9004 => "MD5 check failed",
        _ => "unknown",
    }
}

pub(crate) fn as_i64(v: &Value) -> Option<i64> {
    v.as_i64().or_else(|| v.as_f64().map(|f| f.round() as i64))
}

fn num(v: &Value, path: &[&str]) -> Option<f64> {
    let mut cur = v;
    for key in path {
        cur = cur.get(key)?;
    }
    cur.as_f64()
}

fn text(v: &Value, path: &[&str]) -> Option<String> {
    let mut cur = v;
    for key in path {
        cur = cur.get(key)?;
    }
    cur.as_str().filter(|s| !s.is_empty()).map(str::to_string)
}

/// State, detail and whether the job was cancelled. `print_status.state` is the fallback for unknown sub-statuses.
pub(crate) fn classify(
    machine: i64,
    sub: i64,
    print_state: Option<&str>,
) -> (PrinterState, Option<String>, bool) {
    let (state, label) = machine_status(machine);
    if machine != 2 {
        let message = match state {
            PrinterState::Idle => None,
            _ if label == "unknown machine status" => {
                Some(format!("unknown machine status {machine}"))
            }
            _ => Some(label.to_string()),
        };
        return (state, message, false);
    }
    if let Some((state, label)) = print_sub_status(sub) {
        let message = (label != "printing").then(|| label.to_string());
        return (state, message, sub == STOPPED);
    }
    match print_state {
        Some("paused") => (PrinterState::Paused, Some("paused".into()), false),
        Some("complete") => (PrinterState::Finished, Some("complete".into()), false),
        Some("cancelled" | "stopped") => (PrinterState::Finished, Some("stopped".into()), true),
        Some("error") => (PrinterState::Error, Some("print error".into()), false),
        _ => (
            PrinterState::Printing,
            Some(format!("unknown print sub-status {sub}")),
            false,
        ),
    }
}

/// Flatten a `1002` result into a [`DeviceStatus`].
pub(crate) fn map_status(device_id: &DeviceId, status: &Value) -> DeviceStatus {
    let machine = status
        .pointer("/machine_status/status")
        .and_then(as_i64)
        .unwrap_or(0);
    let sub = status
        .pointer("/machine_status/sub_status")
        .and_then(as_i64)
        .unwrap_or(0);
    let print_state = status
        .pointer("/print_status/state")
        .and_then(Value::as_str);
    let (mut state, mut message, job_cancelled) = classify(machine, sub, print_state);

    // An active exception is an error, unless the job already ended (a stop or a finish leaves old ones around).
    let exceptions: Vec<i64> = status
        .pointer("/machine_status/exception_status")
        .and_then(Value::as_array)
        .map(|a| a.iter().filter_map(as_i64).filter(|c| *c != 0).collect())
        .unwrap_or_default();
    if !exceptions.is_empty() && state != PrinterState::Finished {
        state = PrinterState::Error;
        message = Some(
            exceptions
                .iter()
                .map(|c| match error_text(*c) {
                    "unknown" => format!("printer exception {c}"),
                    t => format!("{t} ({c})"),
                })
                .collect::<Vec<_>>()
                .join(", "),
        );
    }

    let job_file = text(status, &["print_status", "filename"]);
    let in_job = matches!(
        state,
        PrinterState::Preparing
            | PrinterState::Printing
            | PrinterState::Paused
            | PrinterState::Finished
            | PrinterState::Error
    ) && job_file.is_some();

    let mut out = DeviceStatus::offline(device_id.clone());
    out.state = state;
    out.job_cancelled = job_cancelled;
    out.message = message;
    out.nozzle_c = num(status, &["extruder", "temperature"]).map(|t| t as f32);
    out.bed_c = num(status, &["heater_bed", "temperature"]).map(|t| t as f32);
    if in_job {
        out.job_file = job_file;
        // `progress` is a percentage; the print status wins over the machine status's copy.
        out.progress = num(status, &["print_status", "progress"])
            .or_else(|| num(status, &["machine_status", "progress"]))
            .map(|p| (p / 100.0).clamp(0.0, 1.0) as f32);
        out.layer = num(status, &["print_status", "current_layer"]).map(|v| v.max(0.0) as u32);
        out.total_layers = num(status, &["print_status", "total_layer"]).map(|v| v.max(0.0) as u32);
        out.remaining_s =
            num(status, &["print_status", "remaining_time_sec"]).map(|v| v.max(0.0) as u32);
    }
    out
}

#[cfg(test)]
mod tests {
    use super::*;
    use serde_json::json;

    fn st(machine: i64, sub: i64) -> Value {
        json!({"machine_status": {"status": machine, "sub_status": sub, "exception_status": []}})
    }

    fn id() -> DeviceId {
        DeviceId::from("dev_test")
    }

    #[test]
    fn every_known_machine_status_maps() {
        use PrinterState::*;
        let want = [
            (0, Busy),
            (1, Idle),
            (3, Busy),
            (4, Busy),
            (5, Preparing),
            (6, Busy),
            (7, Busy),
            (8, Busy),
            (9, Busy),
            (10, Preparing),
            (11, Busy),
            (12, Busy),
            (13, Busy),
            (14, Error),
            (15, Busy),
        ];
        for (code, state) in want {
            assert_eq!(map_status(&id(), &st(code, 0)).state, state, "code {code}");
        }
        // Printing without a known sub-status stays an active job, never idle.
        assert_eq!(map_status(&id(), &st(2, 0)).state, Printing);
    }

    #[test]
    fn every_known_print_sub_status_maps() {
        use PrinterState::*;
        let want = [
            (1045, Preparing),
            (1096, Preparing),
            (1405, Preparing),
            (1906, Preparing),
            (2075, Printing),
            (2077, Finished),
            (2401, Preparing),
            (2402, Printing),
            (2501, Printing), // pausing: still a job, its progress stays visible
            (2502, Paused),
            (2503, Busy),
            (2504, Finished),
            (2505, Paused),
            (2801, Preparing),
            (2802, Printing),
            (2901, Preparing),
            (2902, Printing),
        ];
        for (sub, state) in want {
            assert_eq!(map_status(&id(), &st(2, sub)).state, state, "sub {sub}");
        }
    }

    #[test]
    fn unknown_codes_are_visible_not_idle() {
        let s = map_status(&id(), &st(99, 0));
        assert_eq!(s.state, PrinterState::Busy);
        assert!(s.message.unwrap().contains("99"));
        let s = map_status(&id(), &st(2, 4242));
        assert_eq!(s.state, PrinterState::Printing);
        assert!(s.message.unwrap().contains("4242"));
    }

    #[test]
    fn transferring_a_file_is_not_evidence_that_a_job_started() {
        let mut v = st(11, 0);
        v["print_status"] = json!({"filename": "queued.gcode", "progress": 100});
        let s = map_status(&id(), &v);
        assert_eq!(s.state, PrinterState::Busy);
        assert!(s.job_file.is_none() && s.progress.is_none());
    }

    #[test]
    fn a_stop_and_a_successful_finish_have_distinct_outcomes() {
        assert!(map_status(&id(), &st(2, 2504)).job_cancelled);
        let mut v = st(2, 4242);
        for state in ["stopped", "cancelled"] {
            v["print_status"] = json!({"state": state});
            assert!(map_status(&id(), &v).job_cancelled);
        }
        // Known sub-status wins over stale print_status fields.
        v["machine_status"]["sub_status"] = json!(2077);
        assert!(!map_status(&id(), &v).job_cancelled);
    }

    #[test]
    fn print_state_is_the_fallback_for_an_unknown_sub_status() {
        let mut v = st(2, 4242);
        v["print_status"] = json!({"state": "paused"});
        assert_eq!(map_status(&id(), &v).state, PrinterState::Paused);
        v["print_status"] = json!({"state": "complete"});
        assert_eq!(map_status(&id(), &v).state, PrinterState::Finished);
        v["print_status"] = json!({"state": "error"});
        assert_eq!(map_status(&id(), &v).state, PrinterState::Error);
    }

    #[test]
    fn exceptions_make_an_error_with_text_unless_the_job_ended() {
        let mut v = st(2, 2402);
        v["machine_status"]["exception_status"] = json!([109]);
        let s = map_status(&id(), &v);
        assert_eq!(s.state, PrinterState::Error);
        assert_eq!(s.message.as_deref(), Some("filament runout (109)"));

        v["machine_status"]["exception_status"] = json!([777]);
        assert_eq!(
            map_status(&id(), &v).message.as_deref(),
            Some("printer exception 777")
        );

        // After a finish or a stop an old exception does not turn the job into an error.
        v["machine_status"]["sub_status"] = json!(2077);
        assert_eq!(map_status(&id(), &v).state, PrinterState::Finished);
        v["machine_status"]["sub_status"] = json!(2504);
        assert_eq!(map_status(&id(), &v).state, PrinterState::Finished);

        // Zero is "no exception".
        let mut v = st(1, 0);
        v["machine_status"]["exception_status"] = json!([0]);
        assert_eq!(map_status(&id(), &v).state, PrinterState::Idle);
    }

    #[test]
    fn error_code_table() {
        for (code, text) in [
            (109, "filament runout"),
            (1000, "access code rejected"),
            (1001, "unknown method"),
            (1003, "invalid parameter"),
            (1004, "file write failed"),
            (1009, "printer busy"),
            (1010, "not printing"),
            (1021, "print file not found"),
            (1026, "no bed mesh: run auto leveling"),
            (9000, "upload offset mismatch"),
            (9001, "file open failed"),
            (9002, "file write error"),
            (9004, "MD5 check failed"),
            (123456, "unknown"),
        ] {
            assert_eq!(error_text(code), text);
        }
    }

    #[test]
    fn job_fields_and_temperatures() {
        let v = json!({
            "machine_status": {"status": 2, "sub_status": 2402, "exception_status": []},
            "print_status": {"filename": "part.gcode", "progress": 42.5, "current_layer": 17,
                             "total_layer": 120, "remaining_time_sec": 3600, "state": "printing"},
            "extruder": {"temperature": 219.8, "target": 220},
            "heater_bed": {"temperature": 60.1, "target": 60},
        });
        let s = map_status(&id(), &v);
        assert_eq!(s.state, PrinterState::Printing);
        assert_eq!(s.job_file.as_deref(), Some("part.gcode"));
        assert!((s.progress.unwrap() - 0.425).abs() < 1e-6);
        assert_eq!(
            (s.layer, s.total_layers, s.remaining_s),
            (Some(17), Some(120), Some(3600))
        );
        assert!((s.nozzle_c.unwrap() - 219.8).abs() < 1e-3);
        assert!((s.bed_c.unwrap() - 60.1).abs() < 1e-3);
        assert_eq!(s.message, None);
    }

    #[test]
    fn idle_hides_leftover_job_fields() {
        let v = json!({
            "machine_status": {"status": 1, "sub_status": 0, "exception_status": []},
            "print_status": {"filename": "old.gcode", "progress": 100, "current_layer": 9, "total_layer": 9},
            "extruder": {"temperature": 30},
        });
        let s = map_status(&id(), &v);
        assert_eq!(s.state, PrinterState::Idle);
        assert!(s.job_file.is_none() && s.progress.is_none() && s.layer.is_none());
        assert_eq!(s.nozzle_c, Some(30.0));
    }

    #[test]
    fn progress_falls_back_to_machine_status_and_is_clamped() {
        let v = json!({
            "machine_status": {"status": 2, "sub_status": 2402, "progress": 250},
            "print_status": {"filename": "a.gcode"},
        });
        assert_eq!(map_status(&id(), &v).progress, Some(1.0));
    }

    #[test]
    fn garbage_status_is_busy_not_a_panic() {
        let s = map_status(&id(), &json!({"machine_status": "nope"}));
        assert_eq!(s.state, PrinterState::Busy);
        let s = map_status(&id(), &json!(null));
        assert_eq!(s.state, PrinterState::Busy);
    }
}
