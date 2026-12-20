//! `export_time_lapse`: save the video of one print, which the person asked for when it was filed.

use super::manage::request_or_explain;
use super::{ToolDeps, failed, parse_input};
use crate::workspace;
use crate::{Tool, ToolContext, ToolError};
use async_trait::async_trait;
use physical_device::{DeviceLookup, TimeLapse};
use physical_printing::PrintService;
use physical_types::PrintRequestId;
use physical_types::permissions::Capability;
use physical_types::printing::PrintRequestState;
use serde::Deserialize;
use serde_json::{Value, json};
use std::sync::Arc;

pub struct ExportTimeLapse {
    printing: Arc<dyn PrintService>,
    devices: Arc<dyn DeviceLookup>,
}

impl ExportTimeLapse {
    pub(super) fn new(deps: &ToolDeps) -> Self {
        Self {
            printing: deps.printing.clone(),
            devices: deps.devices.clone(),
        }
    }
}

#[derive(Deserialize)]
struct ExportInput {
    request_id: String,
    folder: String,
}

#[async_trait]
impl Tool for ExportTimeLapse {
    fn name(&self) -> &str {
        "export_time_lapse"
    }
    fn description(&self) -> &str {
        "Save the time-lapse video of one finished print into a folder of the project. Works only for a print filed \
         with `time_lapse: true` that has ended, and gives only that print's video. Call it when the person wants \
         the video. The printer makes the video only when asked, and only while it is idle: the first call may \
         answer `rendering`. Then tell the person it takes a few minutes and end your turn; do not call it in a \
         loop. The video shows the person's printer and room: keep it out of git, pull requests and uploads \
         unless they ask for that."
    }
    fn input_schema(&self) -> Value {
        json!({
            "type": "object",
            "required": ["request_id", "folder"],
            "properties": {
                "request_id": {"type": "string", "description": "The print's `request_id`, from `file_print_request`."},
                "folder": {"type": "string", "description": "Absolute path of an existing folder in your project to save the video in."}
            },
            "additionalProperties": false
        })
    }
    fn capability(&self) -> Capability {
        Capability::Camera
    }
    async fn call(&self, ctx: &ToolContext, input: Value) -> Result<Value, ToolError> {
        let input: ExportInput = parse_input(self.name(), input)?;
        let id = PrintRequestId::from(input.request_id.trim());
        let request = request_or_explain(self.printing.as_ref(), &id).await?;
        if !request.time_lapse {
            return Err(ToolError::InvalidInput(format!(
                "`{id}` was not filed with `time_lapse`, so no video of it was asked for. Nothing was read from \
                 the printer."
            )));
        }
        use PrintRequestState::{Cancelled, Done, Failed};
        if !matches!(request.state, Done | Failed | Cancelled) {
            return Err(ToolError::InvalidInput(format!(
                "`{id}` has not ended yet. Export the video after the print; the server messages you then."
            )));
        }
        let folder = workspace::resolve_folder(&ctx.roots, &input.folder).await?;
        let printer_file = request.printer_file();
        let stem = printer_file.trim_end_matches(".gcode");
        let target = folder.join(format!("{stem}-time-lapse.mp4"));
        if tokio::fs::symlink_metadata(&target).await.is_ok() {
            return Err(ToolError::InvalidInput(format!(
                "`{}` is already there and was not replaced.",
                target.display()
            )));
        }
        workspace::ensure_writable(&folder).await?;
        let device = self.devices.get(&request.device_id).ok_or_else(|| {
            ToolError::Failed(format!(
                "The printer `{}` of this print is no longer configured.",
                request.device_id
            ))
        })?;
        let clip = device
            .time_lapse(&printer_file)
            .await
            .map_err(|e| failed("Could not get the time-lapse", e))?;
        Ok(match clip {
            TimeLapse::NotRecorded => json!({
                "request_id": id,
                "status": "not_recorded",
                "message": "The printer has no recording of this print. Tell the person; a new print is the only way \
                            to get one.",
            }),
            TimeLapse::Rendering => json!({
                "request_id": id,
                "status": "rendering",
                "message": "The printer is making the video, which takes a few minutes. Tell the person and end your \
                            turn. Call this again when they ask; do not poll.",
            }),
            TimeLapse::Ready(video) => {
                workspace::write_file_no_follow(&target, &video).await?;
                json!({
                    "request_id": id,
                    "status": "saved",
                    "path": target.display().to_string(),
                    "size_bytes": video.len(),
                    "message": "Saved. It shows the person's printer and room: keep it out of git and uploads unless \
                                they ask.",
                })
            }
        })
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::testkit::*;
    use bytes::Bytes;
    use physical_types::permissions::PermissionMode;

    fn ended(f: &Fixture, time_lapse: bool) -> PrintRequestId {
        let id = f.put_request("dev_one", PrintRequestState::Done);
        let mut requests = f.printing.requests.lock().unwrap();
        let r = requests.iter_mut().find(|r| r.id == id).unwrap();
        r.time_lapse = time_lapse;
        r.file_name = Some("bracket".into());
        id
    }

    async fn export(f: &Fixture, id: &PrintRequestId) -> Result<Value, ToolError> {
        let input = json!({"request_id": id, "folder": f.workspace.display().to_string()});
        ExportTimeLapse::new(&f.deps())
            .call(&f.ctx(PermissionMode::Plan), input)
            .await
    }

    #[tokio::test]
    async fn saves_only_the_clip_of_the_given_print_and_never_replaces_a_file() {
        let f = Fixture::new();
        let id = ended(&f, true);
        let printer = &f.devices.0[0];
        assert_eq!(export(&f, &id).await.unwrap()["status"], "not_recorded");
        *printer.time_lapse.lock().unwrap() = TimeLapse::Rendering;
        assert_eq!(export(&f, &id).await.unwrap()["status"], "rendering");
        let target = f.workspace.join("bracket-time-lapse.mp4");
        assert!(!target.exists());
        *printer.time_lapse.lock().unwrap() = TimeLapse::Ready(Bytes::from_static(b"video"));
        let out = export(&f, &id).await.unwrap();
        assert_eq!(
            (&out["status"], &out["size_bytes"]),
            (&json!("saved"), &json!(5))
        );
        assert_eq!(std::fs::read(&target).unwrap(), b"video");
        assert_eq!(
            *printer.time_lapses_asked.lock().unwrap(),
            vec!["bracket.gcode"; 3]
        );
        std::fs::write(&target, b"mine").unwrap();
        assert!(matches!(
            export(&f, &id).await,
            Err(ToolError::InvalidInput(_))
        ));
        assert_eq!(std::fs::read(&target).unwrap(), b"mine");
    }

    #[tokio::test]
    async fn refuses_a_print_nobody_asked_to_record_one_that_runs_and_a_folder_outside() {
        let f = Fixture::new();
        let unasked = ended(&f, false);
        let running = ended(&f, true);
        f.printing.set_state(&running, PrintRequestState::Running);
        for id in [&unasked, &running] {
            assert!(matches!(
                export(&f, id).await,
                Err(ToolError::InvalidInput(_))
            ));
        }
        let outside = json!({"request_id": ended(&f, true), "folder": "/"});
        assert!(
            ExportTimeLapse::new(&f.deps())
                .call(&f.ctx(PermissionMode::Plan), outside)
                .await
                .is_err()
        );
        assert!(f.devices.0[0].time_lapses_asked.lock().unwrap().is_empty());
    }
}
