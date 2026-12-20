//! The opt-in print log: for each print, its metadata and how it turned out, kept on this machine.
//!
//! Off by default (`[print_log] enabled = true` in `server.toml`). It is one file, `<data_dir>/print-log.jsonl`, one
//! JSON object per line, append-only and never rewritten. Two kinds of line:
//!
//! - `print`: the server writes it when a print ends, from what the print request knows.
//! - `outcome`: an agent writes it when the person says how a print turned out (`record_observation` with a
//!   `print_request_id`).
//!
//! A field the server does not know is `null`; nothing is guessed. The log builds on the memory of the physical world
//! (`observations.jsonl`) and is read back joined per print by `physical-server print-log`.

use crate::queue::local_time;
use crate::world::ObservedBy;
use physical_types::Ts;
use physical_types::device::DeviceInfo;
use physical_types::filament::Spool;
use physical_types::printing::{PrintRequest, PrintRequestState};
use serde::{Deserialize, Serialize};
use std::collections::{BTreeMap, HashMap};
use std::path::PathBuf;
use tokio::io::AsyncWriteExt;
use tokio::sync::Mutex;

/// How a print ended. Only these three are logged.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Deserialize, Serialize)]
#[serde(rename_all = "snake_case")]
pub enum PrintOutcome {
    Done,
    Failed,
    Cancelled,
}

impl PrintOutcome {
    /// The outcome of a print that moved to `to`, if it ended in one the log keeps.
    pub fn of(to: PrintRequestState) -> Option<Self> {
        match to {
            PrintRequestState::Done => Some(Self::Done),
            PrintRequestState::Failed => Some(Self::Failed),
            PrintRequestState::Cancelled => Some(Self::Cancelled),
            _ => None,
        }
    }
}

/// One line of the file.
#[derive(Clone, Debug, PartialEq, Serialize, Deserialize)]
#[serde(tag = "kind", rename_all = "snake_case")]
pub enum PrintLogEntry {
    Print(Box<PrintRecord>),
    Outcome(OutcomeRecord),
}

/// The server's line for a print that ended.
#[derive(Clone, Debug, PartialEq, Serialize, Deserialize)]
pub struct PrintRecord {
    /// When the server wrote the line, RFC 3339 with the machine's offset.
    pub at: String,
    pub request_id: String,
    pub title: String,
    pub outcome: PrintOutcome,
    /// Why it failed or was stopped, when the server recorded one.
    pub reason: Option<String>,
    pub printer: PrinterRecord,
    pub filament: FilamentRecord,
    pub preset: PresetRecord,
    /// The slicer settings the requester gave, name → value. Not a diff against the preset.
    pub settings_changed: BTreeMap<String, String>,
    pub weight_g: f32,
    pub print_time_s: PrintTimeRecord,
    /// Bounding box of the part, `[x, y, z]` in mm. Null: a print request does not keep it.
    pub size_mm: Option<[f32; 3]>,
}

#[derive(Clone, Debug, PartialEq, Serialize, Deserialize)]
pub struct PrinterRecord {
    pub device_id: String,
    /// Null when the printer is no longer configured.
    pub name: Option<String>,
    pub model: Option<String>,
}

#[derive(Clone, Debug, PartialEq, Serialize, Deserialize)]
pub struct FilamentRecord {
    pub material: String,
    /// From the spool the request named, while that spool still exists.
    pub color: Option<String>,
    pub brand: Option<String>,
    pub diameter_mm: Option<f32>,
    pub spool_id: Option<String>,
}

/// Slicer preset names. The request keeps only the preset family, so the names are null today.
#[derive(Clone, Debug, PartialEq, Serialize, Deserialize)]
pub struct PresetRecord {
    pub family: String,
    pub printer: Option<String>,
    pub process: Option<String>,
    pub filament: Option<String>,
}

#[derive(Clone, Debug, PartialEq, Serialize, Deserialize)]
pub struct PrintTimeRecord {
    /// The slicer's estimate, seconds.
    pub estimated: u32,
    /// Null: the server does not time the print on the printer.
    pub actual: Option<u32>,
}

/// An agent's line: how a print turned out, as the person said it.
#[derive(Clone, Debug, PartialEq, Serialize, Deserialize)]
pub struct OutcomeRecord {
    pub at: String,
    pub request_id: String,
    pub text: String,
    pub by: ObservedBy,
}

impl PrintRecord {
    /// The record for a print that ended as `outcome`. `device` and `spool` are what the server could look up; `None`
    /// leaves their fields null.
    pub fn new(
        req: &PrintRequest,
        outcome: PrintOutcome,
        reason: Option<String>,
        device: Option<&DeviceInfo>,
        spool: Option<&Spool>,
        at: Ts,
    ) -> Self {
        Self {
            at: local_time(at),
            request_id: req.id.to_string(),
            title: req.title.clone(),
            outcome,
            reason,
            printer: PrinterRecord {
                device_id: req.device_id.to_string(),
                name: device.map(|d| d.name.clone()),
                model: device.map(|d| d.model.clone()),
            },
            filament: FilamentRecord {
                material: req.summary.material.clone(),
                color: spool.map(|s| s.color.clone()),
                brand: spool.and_then(|s| s.brand.clone()),
                diameter_mm: spool.map(|s| s.diameter_mm),
                spool_id: req.spool_id.as_ref().map(|id| id.to_string()),
            },
            preset: PresetRecord {
                family: req.summary.preset_family.clone(),
                printer: None,
                process: None,
                filament: None,
            },
            settings_changed: req.summary.settings.clone(),
            weight_g: req.summary.weight_g,
            print_time_s: PrintTimeRecord {
                estimated: req.summary.time_s,
                actual: None,
            },
            size_mm: req.summary.size_mm,
        }
    }
}

impl OutcomeRecord {
    pub fn new(request_id: String, text: String, at: Ts) -> Self {
        Self {
            at: local_time(at),
            request_id,
            text,
            by: ObservedBy::Agent,
        }
    }
}

/// One print with everything the log says about it.
#[derive(Clone, Debug, PartialEq, Serialize)]
pub struct JoinedPrint {
    pub request_id: String,
    /// Null when only outcomes name it: the print ended before the log was on.
    pub print: Option<PrintRecord>,
    /// How it turned out, as the agents wrote it, oldest first.
    pub outcomes: Vec<OutcomeRecord>,
}

/// Group the lines by print request. The result is newest first: by the last line that names each print.
pub fn join(entries: &[PrintLogEntry]) -> Vec<JoinedPrint> {
    let mut slot_of: HashMap<String, usize> = HashMap::new();
    // (line of the last entry naming the print, the print)
    let mut joined: Vec<(usize, JoinedPrint)> = Vec::new();
    for (line, entry) in entries.iter().enumerate() {
        let id = match entry {
            PrintLogEntry::Print(p) => &p.request_id,
            PrintLogEntry::Outcome(o) => &o.request_id,
        };
        let slot = *slot_of.entry(id.clone()).or_insert_with(|| {
            joined.push((
                line,
                JoinedPrint {
                    request_id: id.clone(),
                    print: None,
                    outcomes: Vec::new(),
                },
            ));
            joined.len() - 1
        });
        let (last, print) = &mut joined[slot];
        *last = line;
        match entry {
            PrintLogEntry::Print(p) => print.print = Some(p.as_ref().clone()),
            PrintLogEntry::Outcome(o) => print.outcomes.push(o.clone()),
        }
    }
    joined.sort_by_key(|a| std::cmp::Reverse(a.0));
    joined.into_iter().map(|(_, p)| p).collect()
}

/// The print log file. One line at a time, so writers never interleave.
pub struct PrintLog {
    path: PathBuf,
    writing: Mutex<()>,
}

impl PrintLog {
    pub fn new(path: PathBuf) -> Self {
        Self {
            path,
            writing: Mutex::new(()),
        }
    }

    /// Append one line. The file is created by the first write.
    pub async fn append(&self, entry: &PrintLogEntry) -> std::io::Result<()> {
        let mut line = serde_json::to_vec(entry)?;
        line.push(b'\n');
        let _one_at_a_time = self.writing.lock().await;
        let mut file = tokio::fs::OpenOptions::new()
            .create(true)
            .append(true)
            .open(&self.path)
            .await?;
        file.write_all(&line).await?;
        file.flush().await
    }

    /// Every line that reads as a record, in file order. A missing file is an empty log; a line that is not a record
    /// is skipped.
    pub async fn read(&self) -> std::io::Result<Vec<PrintLogEntry>> {
        let text = match tokio::fs::read(&self.path).await {
            Ok(bytes) => String::from_utf8_lossy(&bytes).into_owned(),
            Err(e) if e.kind() == std::io::ErrorKind::NotFound => String::new(),
            Err(e) => return Err(e),
        };
        Ok(text
            .lines()
            .filter_map(|line| serde_json::from_str(line).ok())
            .collect())
    }

    /// The log joined per print, newest first.
    pub async fn joined(&self) -> std::io::Result<Vec<JoinedPrint>> {
        Ok(join(&self.read().await?))
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use physical_types::device::DeviceKind;
    use physical_types::ids::{DeviceId, SpoolId};
    use physical_types::printing::PrintSummary;
    use physical_types::{BlobRef, PrintRequestId};

    fn request(id: &str, title: &str) -> PrintRequest {
        PrintRequest {
            id: PrintRequestId::from(id),
            device_id: DeviceId::from("dev_cc2"),
            title: title.into(),
            file_name: None,
            note: String::new(),
            model: None,
            gcode: BlobRef {
                sha256: "a".repeat(64),
                size: 1,
                name: None,
                media_type: None,
            },
            summary: PrintSummary {
                weight_g: 12.5,
                time_s: 1800,
                layers: 120,
                material: "PETG".into(),
                nozzle_c: 240.0,
                bed_c: 80.0,
                preset_family: "elegoo-cc2".into(),
                settings: [("infill".to_string(), "20".to_string())].into(),
                size_mm: Some([40.0, 20.0, 12.5]),
            },
            spool_id: None,
            time_lapse: false,
            state: PrintRequestState::Done,
            created: Ts(0),
            updated: Ts(0),
            reason: None,
        }
    }

    fn device() -> DeviceInfo {
        DeviceInfo {
            id: DeviceId::from("dev_cc2"),
            kind: DeviceKind::Printer,
            driver: "elegoo-cc2".into(),
            name: "Centauri Carbon 2".into(),
            model: "Elegoo Centauri Carbon 2".into(),
        }
    }

    fn print(id: &str, outcome: PrintOutcome) -> PrintLogEntry {
        PrintLogEntry::Print(Box::new(PrintRecord::new(
            &request(id, "Hook v3"),
            outcome,
            None,
            Some(&device()),
            None,
            Ts(1_000),
        )))
    }

    fn outcome(id: &str, text: &str) -> PrintLogEntry {
        PrintLogEntry::Outcome(OutcomeRecord::new(id.into(), text.into(), Ts(2_000)))
    }

    #[test]
    fn a_print_line_says_only_what_the_server_knows() {
        let rec = PrintRecord::new(
            &request("preq_1", "Hook"),
            PrintOutcome::Failed,
            Some("nozzle clog".into()),
            None,
            None,
            Ts(0),
        );
        assert_eq!(rec.printer.device_id, "dev_cc2");
        assert!(rec.printer.name.is_none() && rec.printer.model.is_none());
        assert!(rec.filament.color.is_none() && rec.filament.brand.is_none());
        assert!(rec.filament.spool_id.is_none());
        assert_eq!(rec.filament.material, "PETG");
        assert!(rec.preset.printer.is_none() && rec.preset.family == "elegoo-cc2");
        assert_eq!(rec.print_time_s.estimated, 1800);
        assert!(rec.print_time_s.actual.is_none());
        assert_eq!(rec.size_mm, Some([40.0, 20.0, 12.5]));
        assert_eq!(rec.reason.as_deref(), Some("nozzle clog"));
        let json: serde_json::Value =
            serde_json::to_value(PrintLogEntry::Print(Box::new(rec))).unwrap();
        assert_eq!(json["kind"], "print");
        assert_eq!(json["outcome"], "failed");
        assert_eq!(json["size_mm"], serde_json::json!([40.0, 20.0, 12.5]));
        assert_eq!(json["settings_changed"]["infill"], "20");
    }

    #[test]
    fn the_printer_and_the_spool_fill_in_their_fields_when_known() {
        let spool = Spool {
            id: SpoolId::from("spool_1"),
            material: "PETG".into(),
            color: "black".into(),
            brand: Some("Acme".into()),
            diameter_mm: 1.75,
            initial_g: 1000.0,
            remaining_g: 900.0,
            loaded_in: None,
        };
        let mut req = request("preq_2", "Bracket");
        req.spool_id = Some(SpoolId::from("spool_1"));
        let rec = PrintRecord::new(
            &req,
            PrintOutcome::Done,
            None,
            Some(&device()),
            Some(&spool),
            Ts(0),
        );
        assert_eq!(rec.printer.name.as_deref(), Some("Centauri Carbon 2"));
        assert_eq!(rec.filament.color.as_deref(), Some("black"));
        assert_eq!(rec.filament.brand.as_deref(), Some("Acme"));
        assert_eq!(rec.filament.spool_id.as_deref(), Some("spool_1"));
    }

    #[tokio::test]
    async fn lines_round_trip_and_join_per_print() {
        let dir = tempfile::tempdir().unwrap();
        let file = dir.path().join("print-log.jsonl");
        let log = PrintLog::new(file.clone());
        assert!(
            log.read().await.unwrap().is_empty(),
            "no file is an empty log"
        );
        assert!(!file.exists(), "reading creates nothing");

        log.append(&print("preq_a", PrintOutcome::Done))
            .await
            .unwrap();
        log.append(&outcome("preq_a", "Fits the drawer, the clip holds."))
            .await
            .unwrap();
        log.append(&print("preq_b", PrintOutcome::Cancelled))
            .await
            .unwrap();
        log.append(&outcome("preq_c", "Printed before the log was on."))
            .await
            .unwrap();
        log.append(&outcome("preq_a", "Second look: the clip cracked."))
            .await
            .unwrap();

        let lines = std::fs::read_to_string(&file).unwrap();
        assert_eq!(lines.lines().count(), 5);
        assert!(
            lines
                .lines()
                .all(|l| l.starts_with('{') && l.ends_with('}'))
        );
        let back = log.read().await.unwrap();
        assert_eq!(back.len(), 5);
        assert_eq!(back[0], print("preq_a", PrintOutcome::Done));

        let joined = log.joined().await.unwrap();
        let ids: Vec<&str> = joined.iter().map(|j| j.request_id.as_str()).collect();
        assert_eq!(ids, ["preq_a", "preq_c", "preq_b"], "newest first");
        assert!(joined[0].print.is_some());
        assert_eq!(joined[0].outcomes.len(), 2);
        assert_eq!(
            joined[0].outcomes[0].text,
            "Fits the drawer, the clip holds."
        );
        assert_eq!(joined[0].outcomes[0].by, ObservedBy::Agent);
        assert!(joined[1].print.is_none(), "outcome without a print line");
        assert_eq!(joined[1].outcomes.len(), 1);
        assert_eq!(
            joined[2].print.as_ref().unwrap().outcome,
            PrintOutcome::Cancelled
        );
        assert!(joined[2].outcomes.is_empty());
    }

    #[tokio::test]
    async fn a_line_that_is_not_a_record_is_skipped() {
        let dir = tempfile::tempdir().unwrap();
        let file = dir.path().join("print-log.jsonl");
        let log = PrintLog::new(file.clone());
        log.append(&outcome("preq_a", "Good.")).await.unwrap();
        let mut text = std::fs::read_to_string(&file).unwrap();
        text.push_str("a note by hand\n{\"kind\":\"weather\"}\n");
        std::fs::write(&file, text).unwrap();
        log.append(&outcome("preq_a", "Still good.")).await.unwrap();
        let back = log.read().await.unwrap();
        assert_eq!(back.len(), 2);
    }
}
