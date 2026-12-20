//! `record_print_summary`: one print's data from G-code to the real part, written by the agent's cheapest model.
//!
//! Only registered when the person set `[print_log] agent_summary = true` (and the print log is on), so without it
//! the tool does not exist and costs no tokens. Like `record_observation` it only adds to a file of the server's own,
//! so it is open in every mode and never asks.
//!
//! The G-code side of a summary is not written by the model: it is the print's own `print` line. The model adds what
//! the server cannot see: what the person said and the measurements. The tool keeps those as structured fields, so
//! there is no place for advice, and works out every difference itself.

use super::{ToolDeps, failed, parse_input};
use crate::queue::local_time;
use crate::{
    CameOut, Measurement, PrintLog, PrintLogEntry, SummaryRecord, Tool, ToolContext, ToolError,
};
use async_trait::async_trait;
use physical_types::permissions::Capability;
use physical_types::{PrintRequestId, Ts};
use serde::Deserialize;
use serde_json::{Value, json};
use std::sync::Arc;

const MAX_TEXT_CHARS: usize = 800;
const MAX_SAID_CHARS: usize = 500;
const MAX_NAME_CHARS: usize = 100;
const MAX_MEASUREMENTS: usize = 20;
/// The largest size a printer in this world makes is well under this; a bigger number is a unit mistake.
const MAX_MM: f64 = 5000.0;

pub struct RecordPrintSummary {
    log: Arc<PrintLog>,
    model: String,
}

impl RecordPrintSummary {
    /// `None` unless summaries are on: the print log is on and `agent_summary_model` is set.
    pub(super) fn new(deps: &ToolDeps) -> Option<Self> {
        Some(Self {
            log: deps.print_log.clone()?,
            model: deps.agent_summary_model.clone()?,
        })
    }
}

#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
struct Input {
    print_request_id: String,
    came_out: CameOut,
    person_said: Option<String>,
    #[serde(default)]
    measurements: Vec<MeasurementInput>,
    text: String,
}

#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
struct MeasurementInput {
    what: String,
    designed_mm: Option<f64>,
    measured_mm: f64,
    with: Option<String>,
}

fn within(field: &str, text: &str, max: usize) -> Result<String, ToolError> {
    let text = text.trim();
    let len = text.chars().count();
    if len > max {
        return Err(ToolError::InvalidInput(format!(
            "`{field}` is {len} characters; the limit is {max}. Shorten it and call the tool again."
        )));
    }
    Ok(text.to_string())
}

fn millimetres(field: &str, v: f64) -> Result<f64, ToolError> {
    if v.is_finite() && v > 0.0 && v <= MAX_MM {
        Ok(v)
    } else {
        Err(ToolError::InvalidInput(format!(
            "`{field}` is {v}; give millimetres, above 0 and at most {MAX_MM}."
        )))
    }
}

#[async_trait]
impl Tool for RecordPrintSummary {
    fn name(&self) -> &str {
        "record_print_summary"
    }

    fn description(&self) -> &str {
        "Record the summary of one print that ended, after the person told you how it came out. The server adds the \
         G-code side itself (settings, layers, temperatures, weight, time, size); you add the real world: the \
         person's own words, every measurement of the printed part next to its designed value, and a short factual \
         paragraph. Data only: no advice, no tips, no reasons the design works. Call it once per print, from the \
         sub-agent on the cheapest model that `physical_briefing` says to use."
    }

    fn input_schema(&self) -> Value {
        json!({
            "type": "object",
            "required": ["print_request_id", "came_out", "text"],
            "properties": {
                "print_request_id": {"type": "string", "description": "The print request it is about. It must have ended."},
                "came_out": {"type": "string", "enum": ["good", "flawed", "unusable", "not_said"], "description": "How the PERSON judged the part. `not_said` if they did not; never your own judgement."},
                "person_said": {"type": "string", "description": "The person's own words about the part, quoted, at most 500 characters. Leave out if they said nothing."},
                "measurements": {
                    "type": "array",
                    "maxItems": MAX_MEASUREMENTS,
                    "description": "Measurements of the real part, in mm. Only numbers someone measured.",
                    "items": {
                        "type": "object",
                        "required": ["what", "measured_mm"],
                        "properties": {
                            "what": {"type": "string", "description": "What was measured, e.g. \"hole diameter\"."},
                            "designed_mm": {"type": "number", "description": "The value in the design (from the CAD file), so the server can work out the difference."},
                            "measured_mm": {"type": "number", "description": "What the person measured."},
                            "with": {"type": "string", "description": "The instrument, e.g. \"calipers\"."}
                        },
                        "additionalProperties": false
                    }
                },
                "text": {"type": "string", "description": "One short paragraph of facts, at most 800 characters: what was printed with which settings, what the G-code said, what the real part showed. No advice and no reasons the design is good."}
            },
            "additionalProperties": false
        })
    }

    fn capability(&self) -> Capability {
        Capability::Memory
    }

    fn annotations(&self) -> Option<Value> {
        Some(json!({"destructiveHint": false, "readOnlyHint": false}))
    }

    async fn call(&self, _ctx: &ToolContext, input: Value) -> Result<Value, ToolError> {
        let input: Input = parse_input(self.name(), input)?;
        let id = input.print_request_id.trim().to_string();
        if !id.starts_with(&format!("{}_", PrintRequestId::PREFIX)) {
            return Err(ToolError::InvalidInput(format!(
                "`print_request_id` `{id}` is not a print request id; they start with `{}_`.",
                PrintRequestId::PREFIX
            )));
        }
        let text = within("text", &input.text, MAX_TEXT_CHARS)?;
        if text.is_empty() {
            return Err(ToolError::InvalidInput("`text` must not be empty.".into()));
        }
        let person_said = Some(within(
            "person_said",
            input.person_said.as_deref().unwrap_or_default(),
            MAX_SAID_CHARS,
        )?)
        .filter(|s| !s.is_empty());
        if input.measurements.len() > MAX_MEASUREMENTS {
            return Err(ToolError::InvalidInput(format!(
                "At most {MAX_MEASUREMENTS} measurements per summary."
            )));
        }
        let mut measurements = Vec::new();
        for m in input.measurements {
            let what = within("measurements.what", &m.what, MAX_NAME_CHARS)?;
            if what.is_empty() {
                return Err(ToolError::InvalidInput(
                    "Each measurement needs `what` it measured.".into(),
                ));
            }
            let measured_mm = millimetres("measurements.measured_mm", m.measured_mm)?;
            let designed_mm = m
                .designed_mm
                .map(|d| millimetres("measurements.designed_mm", d))
                .transpose()?;
            let with = Some(within(
                "measurements.with",
                m.with.as_deref().unwrap_or_default(),
                MAX_NAME_CHARS,
            )?)
            .filter(|w| !w.is_empty());
            measurements.push(Measurement {
                what,
                designed_mm,
                measured_mm,
                difference_mm: designed_mm.map(|d| measured_mm - d),
                with,
            });
        }

        // A summary without the print's own line would have no G-code side, which is what it is for.
        let known = self
            .log
            .joined()
            .await
            .map_err(|e| failed("Reading the print log", e))?
            .into_iter()
            .any(|j| j.request_id == id && j.print.is_some());
        if !known {
            return Err(ToolError::InvalidInput(format!(
                "`{id}` is not in the print log: it has not ended yet, or the log was off when it did. Nothing was \
                 recorded."
            )));
        }

        let differences: Vec<Value> = measurements
            .iter()
            .filter_map(|m| {
                m.difference_mm.map(
                    |d| json!({"what": m.what, "difference_mm": (d * 1000.0).round() / 1000.0}),
                )
            })
            .collect();
        let record = SummaryRecord {
            at: local_time(Ts::now()),
            request_id: id,
            model_asked: self.model.clone(),
            came_out: input.came_out,
            person_said,
            measurements,
            text,
        };
        self.log
            .append(&PrintLogEntry::Summary(Box::new(record)))
            .await
            .map_err(|e| failed("Saving the summary", e))?;
        Ok(
            json!({"ok": true, "differences": differences, "message": "Recorded. Do not write another summary for this print."}),
        )
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::testkit::*;
    use crate::{PrintOutcome, PrintRecord};
    use physical_printing::PrintService;
    use physical_types::permissions::PermissionMode;

    /// A registry with summaries on, and a print that ended in its log.
    async fn on() -> (Fixture, crate::ToolRegistry, String) {
        let f = Fixture::new();
        let mut deps = f.deps();
        deps.agent_summary_model = Some("haiku".into());
        let log = deps.print_log.clone().unwrap();
        let r = crate::standard_registry(deps);
        let id = f.put_request("dev_a", physical_types::printing::PrintRequestState::Done);
        let req = f.printing.get(&id).await.unwrap();
        log.append(&PrintLogEntry::Print(Box::new(PrintRecord::new(
            &req,
            PrintOutcome::Done,
            None,
            None,
            None,
            Ts(1_000),
        ))))
        .await
        .unwrap();
        (f, r, id.to_string())
    }

    #[tokio::test]
    async fn without_the_flag_the_tool_does_not_exist() {
        let f = Fixture::new();
        assert!(RecordPrintSummary::new(&f.deps()).is_none());
        assert!(
            !f.registry()
                .tools()
                .any(|t| t.name() == "record_print_summary"),
            "off means no tool, so no description in any session"
        );
        let mut deps = f.deps();
        deps.agent_summary_model = Some("haiku".into());
        deps.print_log = None;
        assert!(
            RecordPrintSummary::new(&deps).is_none(),
            "no log, nowhere to write"
        );
    }

    #[tokio::test]
    async fn a_summary_keeps_the_numbers_and_works_out_the_differences() {
        let (f, r, id) = on().await;
        let ctx = f.ctx(PermissionMode::Ask);
        let out = r
            .invoke(
                &ctx,
                "record_print_summary",
                json!({
                    "print_request_id": id,
                    "came_out": "flawed",
                    "person_said": " Fits, but the hole is tight. ",
                    "measurements": [
                        {"what": "hole diameter", "designed_mm": 6.0, "measured_mm": 5.7, "with": "calipers"},
                        {"what": "height", "measured_mm": 12.4}
                    ],
                    "text": "PETG at 240 °C. The hole came out 0.3 mm small."
                }),
            )
            .await
            .unwrap();
        assert_eq!(
            out["differences"],
            json!([{"what": "hole diameter", "difference_mm": -0.3}])
        );

        let joined = PrintLog::new(f.print_log_file()).joined().await.unwrap();
        let s = &joined[0].summaries[0];
        assert_eq!(s.model_asked, "haiku");
        assert_eq!(s.came_out, CameOut::Flawed);
        assert_eq!(
            s.person_said.as_deref(),
            Some("Fits, but the hole is tight.")
        );
        assert_eq!(s.measurements[1].difference_mm, None);
    }

    #[tokio::test]
    async fn bad_input_and_unknown_prints_are_refused_and_nothing_is_written() {
        let (f, r, id) = on().await;
        let ctx = f.ctx(PermissionMode::Plan);
        let ok = |extra: Value| {
            let mut v = json!({"print_request_id": id, "came_out": "good", "text": "Facts."});
            for (k, x) in extra.as_object().unwrap() {
                v[k] = x.clone();
            }
            v
        };
        for bad in [
            ok(json!({"print_request_id": "nope"})),
            ok(json!({"print_request_id": "preq_unknown"})),
            ok(json!({"text": "  "})),
            ok(json!({"text": "x".repeat(801)})),
            ok(json!({"person_said": "x".repeat(501)})),
            ok(json!({"came_out": "great"})),
            ok(json!({"advice": "use more infill"})),
            ok(json!({"measurements": [{"what": "x", "measured_mm": -1.0}]})),
            ok(json!({"measurements": [{"what": "x", "measured_mm": 60000.0}]})),
            ok(json!({"measurements": [{"what": " ", "measured_mm": 1.0}]})),
            ok(json!({"measurements": vec![json!({"what": "x", "measured_mm": 1.0}); 21]})),
        ] {
            assert!(
                matches!(
                    r.invoke(&ctx, "record_print_summary", bad.clone()).await,
                    Err(ToolError::InvalidInput(_))
                ),
                "{bad}"
            );
        }
        let joined = PrintLog::new(f.print_log_file()).joined().await.unwrap();
        assert!(joined[0].summaries.is_empty());
    }
}
