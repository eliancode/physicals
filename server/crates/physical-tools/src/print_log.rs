//! The opt-in print log: for each print, its metadata and how it turned out, kept on this machine.
//!
//! Off by default (`[print_log] enabled = true` in `server.toml`). It is one file, `<data_dir>/print-log.jsonl`, one
//! JSON object per line, append-only and never rewritten. Two kinds of line:
//!
//! - `print`: the server writes it when a print ends, from what the print request knows.
//! - `outcome`: an agent writes it when the person says how a print turned out (`record_observation` with a
//!   `print_request_id`).
//! - `summary`: only with `[print_log] agent_summary = true`: the data of one print from G-code to the real part, written
//!   by an agent's cheapest model (`record_print_summary`).
//!
//! A field the server does not know is `null`; nothing is guessed. The log builds on the memory of the physical world
//! (`observations.jsonl`) and is read back joined per print by `physical-server print-log`.
//!
//! For people there is also a folder (`[print_log] folder`) with one subfolder per print: `print.md` says the same in
//! Markdown, and `photos/` holds the camera's photos when `photos = true`. `print.md` is only ever appended to, so
//! what the person writes in it stays.
//!
//! **Nothing here leaves this computer.** These files are written to the local disk and no code sends them anywhere.
//! Keep it that way: see `docs/print-log.md`, which promises it.

use crate::queue::local_time;
use crate::world::ObservedBy;
use physical_types::Ts;
use physical_types::device::DeviceInfo;
use physical_types::filament::Spool;
use physical_types::printing::{PrintRequest, PrintRequestState};
use serde::{Deserialize, Serialize};
use std::collections::{BTreeMap, HashMap};
use std::path::{Path, PathBuf};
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
    Summary(Box<SummaryRecord>),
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
    /// The sliced weight of the whole print.
    pub weight_g: f32,
    /// What it used, an estimate when it ended early. Null when that is not known, and in lines written before it was
    /// kept.
    #[serde(default)]
    pub used_g: Option<f32>,
    pub print_time_s: PrintTimeRecord,
    /// Bounding box of the part, `[x, y, z]` in mm. Null: a print request does not keep it.
    pub size_mm: Option<[f32; 3]>,
    /// From the G-code. Null in lines written before they were kept.
    #[serde(default)]
    pub layers: Option<u32>,
    #[serde(default)]
    pub nozzle_c: Option<f32>,
    #[serde(default)]
    pub bed_c: Option<f32>,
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
            used_g: None,
            print_time_s: PrintTimeRecord {
                estimated: req.summary.time_s,
                actual: None,
            },
            size_mm: req.summary.size_mm,
            layers: Some(req.summary.layers),
            nozzle_c: Some(req.summary.nozzle_c),
            bed_c: Some(req.summary.bed_c),
        }
    }
}

/// How the person judged the part. Only what they said: the server and the model never decide it.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Deserialize, Serialize)]
#[serde(rename_all = "snake_case")]
pub enum CameOut {
    Good,
    Flawed,
    Unusable,
    /// The person did not say.
    NotSaid,
}

impl CameOut {
    pub fn label(self) -> &'static str {
        match self {
            Self::Good => "good",
            Self::Flawed => "flawed",
            Self::Unusable => "unusable",
            Self::NotSaid => "not said",
        }
    }
}

/// One real-world measurement of the printed part, next to the value it was designed to have.
#[derive(Clone, Debug, PartialEq, Serialize, Deserialize)]
pub struct Measurement {
    /// What was measured, e.g. "hole diameter".
    pub what: String,
    /// The value in the design (the CAD file), mm. Null when the agent had none.
    pub designed_mm: Option<f64>,
    pub measured_mm: f64,
    /// `measured_mm - designed_mm`, worked out by the server. Null without a designed value.
    pub difference_mm: Option<f64>,
    /// The instrument, e.g. "calipers". Null when not said.
    pub with: Option<String>,
}

/// An agent's data line for one print: its G-code side is the `print` line, this is the rest, up to the real part.
#[derive(Clone, Debug, PartialEq, Serialize, Deserialize)]
pub struct SummaryRecord {
    pub at: String,
    pub request_id: String,
    /// The model the person configured for summaries. The server cannot see which model ran.
    pub model_asked: String,
    pub came_out: CameOut,
    /// The person's own words about the part, as they said them. Null when they said nothing.
    pub person_said: Option<String>,
    pub measurements: Vec<Measurement>,
    /// Facts only, in one short paragraph. No advice, and no reasons the design is good.
    pub text: String,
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
    /// The data summaries, oldest first. Empty unless `[print_log] agent_summary` is on.
    pub summaries: Vec<SummaryRecord>,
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
            PrintLogEntry::Summary(m) => &m.request_id,
        };
        let slot = *slot_of.entry(id.clone()).or_insert_with(|| {
            joined.push((
                line,
                JoinedPrint {
                    request_id: id.clone(),
                    print: None,
                    outcomes: Vec::new(),
                    summaries: Vec::new(),
                },
            ));
            joined.len() - 1
        });
        let (last, print) = &mut joined[slot];
        *last = line;
        match entry {
            PrintLogEntry::Print(p) => print.print = Some(p.as_ref().clone()),
            PrintLogEntry::Outcome(o) => print.outcomes.push(o.clone()),
            PrintLogEntry::Summary(m) => print.summaries.push(m.as_ref().clone()),
        }
    }
    joined.sort_by_key(|a| std::cmp::Reverse(a.0));
    joined.into_iter().map(|(_, p)| p).collect()
}

/// The photo taken once the print is over, in the print's `photos` folder.
pub const AFTER_PRINT_PHOTO: &str = "after-print.jpg";

/// The print log file, and the folder with one subfolder per print. One write at a time, so writers never interleave.
pub struct PrintLog {
    path: PathBuf,
    /// `None`: only the JSON lines are written.
    folder: Option<PathBuf>,
    writing: Mutex<()>,
}

impl PrintLog {
    pub fn new(path: PathBuf) -> Self {
        Self {
            path,
            folder: None,
            writing: Mutex::new(()),
        }
    }

    /// Where each print's folder goes. `None`: only the JSON lines are written.
    pub fn folder(&self) -> Option<&Path> {
        self.folder.as_deref()
    }

    /// Also keep a Markdown record of each print, and its photos, under `folder`.
    pub fn with_folder(mut self, folder: PathBuf) -> Self {
        self.folder = Some(folder);
        self
    }

    /// Append one line, and the same to the print's `print.md`. The files are created by the first write.
    pub async fn append(&self, entry: &PrintLogEntry) -> std::io::Result<()> {
        let mut line = serde_json::to_vec(entry)?;
        line.push(b'\n');
        let _one_at_a_time = self.writing.lock().await;
        append_to(&self.path, &line).await?;
        let Some(folder) = &self.folder else {
            return Ok(());
        };
        let (id, title, text) = match entry {
            PrintLogEntry::Print(p) => (&p.request_id, p.title.as_str(), print_markdown(p)),
            PrintLogEntry::Outcome(o) => (&o.request_id, "", outcome_markdown(o)),
            PrintLogEntry::Summary(m) => (&m.request_id, "", summary_markdown(m)),
        };
        let dir = print_folder(folder, id, title).await?;
        let file = dir.join("print.md");
        if !matches!(entry, PrintLogEntry::Print(_)) && !tokio::fs::try_exists(&file).await? {
            append_to(&file, format!("# Print {id}\n\n").as_bytes()).await?;
        }
        append_to(&file, text.as_bytes()).await
    }

    /// The print's `photos` folder, created if needed. `None` without a record folder.
    pub async fn create_photos_dir(&self, req: &PrintRequest) -> std::io::Result<Option<PathBuf>> {
        let Some(folder) = &self.folder else {
            return Ok(None);
        };
        let _one_at_a_time = self.writing.lock().await;
        let dir = print_folder(folder, req.id.as_str(), &req.title)
            .await?
            .join("photos");
        private_dir(&dir).await?;
        Ok(Some(dir))
    }

    /// The print's `photos` folder, if there is one. Creates nothing.
    pub async fn photos_dir(&self, request_id: &str) -> Option<PathBuf> {
        let dir = find_print_folder(self.folder.as_ref()?, request_id)
            .await
            .ok()??
            .join("photos");
        dir.is_dir().then_some(dir)
    }

    /// Save a photo of a running print, named after `at`.
    pub async fn save_photo(&self, req: &PrintRequest, at: Ts, jpeg: &[u8]) -> std::io::Result<()> {
        let time: String = local_time(at).chars().take(19).collect();
        self.write_photo(req, &format!("{}.jpg", time.replace(':', "-")), jpeg)
            .await
    }

    /// Save the photo of a print that is over, and show it in `print.md`.
    pub async fn save_after_print_photo(
        &self,
        req: &PrintRequest,
        jpeg: &[u8],
    ) -> std::io::Result<()> {
        self.write_photo(req, AFTER_PRINT_PHOTO, jpeg).await?;
        let Some(folder) = &self.folder else {
            return Ok(());
        };
        let _one_at_a_time = self.writing.lock().await;
        let dir = print_folder(folder, req.id.as_str(), &req.title).await?;
        let link = format!("![After the print](photos/{AFTER_PRINT_PHOTO})\n\n");
        append_to(&dir.join("print.md"), link.as_bytes()).await
    }

    async fn write_photo(
        &self,
        req: &PrintRequest,
        name: &str,
        jpeg: &[u8],
    ) -> std::io::Result<()> {
        match self.create_photos_dir(req).await? {
            Some(dir) => tokio::fs::write(dir.join(name), jpeg).await,
            None => Ok(()),
        }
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

async fn append_to(path: &Path, bytes: &[u8]) -> std::io::Result<()> {
    let mut file = tokio::fs::OpenOptions::new()
        .create(true)
        .append(true)
        .open(path)
        .await?;
    file.write_all(bytes).await?;
    file.flush().await
}

/// Create `dir` so that only this user can open it: photos show the person's room.
async fn private_dir(dir: &Path) -> std::io::Result<()> {
    tokio::fs::DirBuilder::new()
        .recursive(true)
        .mode(0o700)
        .create(dir)
        .await
}

/// The id as the end of a folder name. An agent may have typed it, so nothing in it can name another folder.
fn id_part(request_id: &str) -> String {
    request_id
        .chars()
        .map(|c| if c.is_ascii_alphanumeric() { c } else { '_' })
        .take(64)
        .collect()
}

async fn find_print_folder(folder: &Path, request_id: &str) -> std::io::Result<Option<PathBuf>> {
    let ending = format!("_{}", id_part(request_id));
    let mut entries = match tokio::fs::read_dir(folder).await {
        Ok(entries) => entries,
        Err(e) if e.kind() == std::io::ErrorKind::NotFound => return Ok(None),
        Err(e) => return Err(e),
    };
    while let Some(entry) = entries.next_entry().await? {
        if entry.file_name().to_string_lossy().ends_with(&ending) {
            return Ok(Some(entry.path()));
        }
    }
    Ok(None)
}

/// The subfolder of one print, `<date>_<title>_<request id>`, created if it is not there. Its `.gitignore` ignores
/// everything in it, so a record folder inside a repository is not committed by accident.
async fn print_folder(folder: &Path, request_id: &str, title: &str) -> std::io::Result<PathBuf> {
    if let Some(dir) = find_print_folder(folder, request_id).await? {
        return Ok(dir);
    }
    let date: String = local_time(Ts::now()).chars().take(10).collect();
    let words: String = title
        .chars()
        .map(|c| {
            if c.is_ascii_alphanumeric() {
                c.to_ascii_lowercase()
            } else {
                ' '
            }
        })
        .collect();
    let mut name = words.split_whitespace().collect::<Vec<_>>().join("-");
    name.truncate(40);
    let name = match name.trim_end_matches('-') {
        "" => "print",
        name => name,
    };
    let dir = folder.join(format!("{date}_{name}_{}", id_part(request_id)));
    private_dir(&dir).await?;
    tokio::fs::write(dir.join(".gitignore"), "*\n").await?;
    Ok(dir)
}

/// The text on one line, so it cannot break the Markdown around it.
fn one_line(text: &str) -> String {
    text.split_whitespace().collect::<Vec<_>>().join(" ")
}

/// `print.md` for a print that ended. What the server does not know is left out.
fn print_markdown(p: &PrintRecord) -> String {
    let outcome = match p.outcome {
        PrintOutcome::Done => "finished",
        PrintOutcome::Failed => "failed",
        PrintOutcome::Cancelled => "stopped",
    };
    let mut rows = vec![("Result", outcome.to_string())];
    if let Some(reason) = &p.reason {
        rows.push(("Why", reason.clone()));
    }
    rows.push(("Ended", p.at.clone()));
    let printer = p.printer.name.as_ref().unwrap_or(&p.printer.device_id);
    rows.push((
        "Printer",
        match &p.printer.model {
            Some(model) if model != printer => format!("{printer} ({model})"),
            _ => printer.clone(),
        },
    ));
    let filament = [
        Some(p.filament.material.clone()),
        p.filament.color.clone(),
        p.filament.brand.clone(),
    ];
    let filament: Vec<String> = filament.into_iter().flatten().collect();
    rows.push(("Filament", filament.join(", ")));
    rows.push(("Weight", format!("{:.1} g", p.weight_g)));
    if let Some(used) = p.used_g.filter(|_| p.outcome != PrintOutcome::Done) {
        rows.push(("Filament used", format!("about {used:.1} g")));
    }
    rows.push((
        "Estimated time",
        format!("{} min", p.print_time_s.estimated.div_ceil(60)),
    ));
    if let Some([x, y, z]) = p.size_mm {
        rows.push(("Size", format!("{x:.1} x {y:.1} x {z:.1} mm")));
    }
    if let Some(layers) = p.layers {
        rows.push(("Layers", layers.to_string()));
    }
    if let (Some(nozzle), Some(bed)) = (p.nozzle_c, p.bed_c) {
        rows.push((
            "Temperatures",
            format!("nozzle {nozzle:.0} °C, bed {bed:.0} °C"),
        ));
    }
    rows.push(("Preset family", p.preset.family.clone()));
    if !p.settings_changed.is_empty() {
        let settings: Vec<String> = p
            .settings_changed
            .iter()
            .map(|(k, v)| format!("{k} = {v}"))
            .collect();
        rows.push(("Settings", settings.join(", ")));
    }
    rows.push(("Request", p.request_id.clone()));
    let mut out = format!("# {}\n\n", one_line(&p.title));
    for (name, value) in rows {
        out += &format!("- **{name}:** {}\n", one_line(&value));
    }
    out + "\n"
}

fn outcome_markdown(o: &OutcomeRecord) -> String {
    format!(
        "**How it turned out** ({}): {}\n\n",
        o.at,
        one_line(&o.text)
    )
}

/// `print.md` section for a data summary: the part as it came out, with every measurement next to its design value.
fn summary_markdown(m: &SummaryRecord) -> String {
    let mut out = format!(
        "## Summary ({}, written by `{}`)\n\n- **Came out:** {}\n",
        m.at,
        one_line(&m.model_asked),
        m.came_out.label()
    );
    if let Some(said) = &m.person_said {
        out += &format!("- **The person said:** \"{}\"\n", one_line(said));
    }
    for x in &m.measurements {
        let designed = match (x.designed_mm, x.difference_mm) {
            (Some(d), Some(diff)) => format!(
                "designed {d:.2} mm, measured {:.2} mm ({diff:+.2} mm)",
                x.measured_mm
            ),
            _ => format!("measured {:.2} mm", x.measured_mm),
        };
        let with = x
            .with
            .as_deref()
            .map(|w| format!(", with {}", one_line(w)))
            .unwrap_or_default();
        out += &format!("- **{}:** {designed}{with}\n", one_line(&x.what));
    }
    out + &format!("\n{}\n\n", one_line(&m.text))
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

    fn only_folder(dir: &Path) -> PathBuf {
        let all: Vec<_> = std::fs::read_dir(dir)
            .unwrap()
            .map(|e| e.unwrap().path())
            .collect();
        assert_eq!(all.len(), 1, "{all:?}");
        all[0].clone()
    }

    #[tokio::test]
    async fn each_print_gets_a_private_folder_with_markdown_and_photos() {
        use std::os::unix::fs::PermissionsExt;
        let dir = tempfile::tempdir().unwrap();
        let folder = dir.path().join("prints");
        let log = PrintLog::new(dir.path().join("print-log.jsonl")).with_folder(folder.clone());
        let req = request("preq_a", "Hook v3");
        assert!(log.photos_dir("preq_a").await.is_none());
        assert!(!folder.exists(), "looking creates nothing");

        log.save_photo(&req, Ts(1_000), b"one").await.unwrap();
        log.append(&print("preq_a", PrintOutcome::Done))
            .await
            .unwrap();
        log.save_after_print_photo(&req, b"two").await.unwrap();
        let print_dir = only_folder(&folder);
        let file = print_dir.join("print.md");
        let mut by_hand = std::fs::read_to_string(&file).unwrap();
        by_hand.push_str("My own note.\n\n");
        std::fs::write(&file, by_hand).unwrap();
        log.append(&outcome("preq_a", "Fits,\n# the clip holds."))
            .await
            .unwrap();

        assert_eq!(only_folder(&folder), print_dir, "one folder per print");
        let name = print_dir.file_name().unwrap().to_str().unwrap();
        assert!(name.ends_with("_hook-v3_preq_a"), "{name}");
        let text = std::fs::read_to_string(&file).unwrap();
        assert!(
            text.starts_with("# Hook v3\n\n- **Result:** finished\n"),
            "{text}"
        );
        assert!(text.contains("- **Size:** 40.0 x 20.0 x 12.5 mm"), "{text}");
        assert!(
            text.contains("![After the print](photos/after-print.jpg)"),
            "{text}"
        );
        assert!(text.contains("My own note."), "{text}");
        assert!(text.ends_with("Fits, # the clip holds.\n\n"), "{text}");

        let photos = log.photos_dir("preq_a").await.unwrap();
        assert_eq!(std::fs::read_dir(&photos).unwrap().count(), 2);
        assert_eq!(
            std::fs::read(photos.join(AFTER_PRINT_PHOTO)).unwrap(),
            b"two"
        );
        assert_eq!(
            std::fs::read_to_string(print_dir.join(".gitignore")).unwrap(),
            "*\n"
        );
        for d in [&folder, &print_dir, &photos] {
            let mode = std::fs::metadata(d).unwrap().permissions().mode();
            assert_eq!(mode & 0o077, 0, "only the user may open {}", d.display());
        }
    }

    #[tokio::test]
    async fn an_id_an_agent_made_up_cannot_leave_the_folder() {
        let dir = tempfile::tempdir().unwrap();
        let folder = dir.path().join("prints");
        let log = PrintLog::new(dir.path().join("print-log.jsonl")).with_folder(folder.clone());
        log.append(&outcome("preq_/../../../escaped", "Good."))
            .await
            .unwrap();
        let print_dir = only_folder(&folder);
        assert!(print_dir.join("print.md").exists());
        let mut top: Vec<_> = std::fs::read_dir(dir.path())
            .unwrap()
            .map(|e| e.unwrap().file_name())
            .collect();
        top.sort();
        assert_eq!(top, ["print-log.jsonl", "prints"]);
    }

    #[test]
    fn a_print_line_from_before_the_gcode_fields_still_reads() {
        let mut json = serde_json::to_value(print("preq_old", PrintOutcome::Done)).unwrap();
        for k in ["layers", "nozzle_c", "bed_c"] {
            json.as_object_mut().unwrap().remove(k);
        }
        let PrintLogEntry::Print(p) = serde_json::from_value(json).unwrap() else {
            panic!("a print line");
        };
        assert_eq!((p.layers, p.nozzle_c, p.bed_c), (None, None, None));
        assert!(
            !print_markdown(&p).contains("Layers"),
            "unknown is left out, not guessed"
        );
    }

    #[tokio::test]
    async fn a_summary_goes_into_print_md_with_the_gcode_side_above_it() {
        let dir = tempfile::tempdir().unwrap();
        let log = PrintLog::new(dir.path().join("print-log.jsonl"))
            .with_folder(dir.path().join("prints"));
        log.append(&print("preq_a", PrintOutcome::Done))
            .await
            .unwrap();
        log.append(&PrintLogEntry::Summary(Box::new(SummaryRecord {
            at: "2026-12-20T15:00:00+01:00".into(),
            request_id: "preq_a".into(),
            model_asked: "haiku".into(),
            came_out: CameOut::Flawed,
            person_said: Some("Fits, but tight.\nSecond line.".into()),
            measurements: vec![
                Measurement {
                    what: "hole".into(),
                    designed_mm: Some(6.0),
                    measured_mm: 5.7,
                    difference_mm: Some(-0.3),
                    with: Some("calipers".into()),
                },
                Measurement {
                    what: "height".into(),
                    designed_mm: None,
                    measured_mm: 12.4,
                    difference_mm: None,
                    with: None,
                },
            ],
            text: "Hole 0.3 mm small.".into(),
        })))
        .await
        .unwrap();
        let md = std::fs::read_to_string(only_folder(&dir.path().join("prints")).join("print.md"))
            .unwrap();
        let (gcode_side, summary) = md.split_once("## Summary").expect("a summary section");
        assert!(
            gcode_side.contains("**Layers:** 120")
                && gcode_side.contains("nozzle 240 °C, bed 80 °C"),
            "{md}"
        );
        assert!(
            summary.contains("written by `haiku`") && summary.contains("**Came out:** flawed"),
            "{md}"
        );
        assert!(
            summary.contains("The person said:** \"Fits, but tight. Second line.\""),
            "{md}"
        );
        assert!(
            summary.contains("designed 6.00 mm, measured 5.70 mm (-0.30 mm), with calipers"),
            "{md}"
        );
        assert!(summary.contains("**height:** measured 12.40 mm\n"), "{md}");
        let joined = log.joined().await.unwrap();
        assert_eq!(joined[0].summaries.len(), 1);
    }
}
