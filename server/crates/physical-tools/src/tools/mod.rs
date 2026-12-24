//! The concrete tools the agent gets, and the standard registry that holds them.
//!
//! Reading and designing are open to the agent in the modes that grant them. Acting on a print is not: filing a
//! request into the queue (`file_print_request`) needs `RequestPrint`; reordering and removing queued ones share that
//! capability. Starting or cancelling a real print needs `StartPrint`, which no mode grants. The server
//! config has to list it in `extra`, and T3 Code asks the person to approve each such call.

mod briefing;
mod cad;
mod devices;
mod feedback;
mod filament;
mod manage;
mod memory;
mod preview;
mod print;
mod show;
mod sims;
mod simulation_card;
mod slice;
mod summary;
mod time_lapse;

use crate::{ToolError, ToolRegistry};
use physical_device::DeviceLookup;
use physical_printing::PrintService;
use physical_store::BlobStore;
use physical_types::BlobRef;
use physical_workers::Slicer;
use serde::de::DeserializeOwned;
use serde_json::{Value, json};
use std::collections::BTreeMap;
use std::path::PathBuf;
use std::sync::Arc;

pub use cad::CadConfig;
pub use preview::ViewerApp;
pub use sims::{InstallJobs, SimsDeps};

/// What the tools need from the rest of the server.
#[derive(Clone)]
pub struct ToolDeps {
    pub blobs: Arc<dyn BlobStore>,
    pub printing: Arc<dyn PrintService>,
    pub slicer: Arc<dyn Slicer>,
    pub devices: Arc<dyn DeviceLookup>,
    /// Where the CAD worker is (python and script).
    pub cad: CadConfig,
    /// Where `file_feedback` appends what agents report.
    pub feedback_file: PathBuf,
    /// Where `file_print_request` writes the part's picture, for agents whose chat shows no cards.
    pub pictures_dir: PathBuf,
    /// The memory of the physical world (`record_observation`, `recall_observations`).
    pub world: Arc<crate::WorldLog>,
    /// Simulation: the engine store, the catalog, the runs and the installs this server started.
    pub sims: SimsDeps,
    /// The opt-in print log. `None` when it is off: nothing is written.
    pub print_log: Option<Arc<crate::PrintLog>>,
    /// The person lets agents see the print photos (`[print_log] show_photos_to_agent`).
    pub show_photos_to_agent: bool,
    /// The model the person chose for print summaries (`[print_log] agent_summary`). `None`: summaries are off, there is
    /// no `record_print_summary` tool, and the briefing says nothing about them or about asking to measure.
    pub agent_summary_model: Option<String>,
}

/// The MCP App for previews, the queue, printers and filament (`apps/viewer.html`).
pub(crate) const VIEWER_URI: &str = "ui://physical/viewer";

/// The `viewer` field of a result: which blob the viewer shows, and how to fetch its data. `kind` is `model` or
/// `gcode`; `sha256` is the blob's hash.
pub(crate) fn viewer(kind: &str, sha256: &str) -> Value {
    json!({
        "kind": kind,
        "data_tool": "preview_data",
        "args": {"kind": kind, "sha256": sha256},
    })
}

/// The `_meta` that tells T3 Code to show the viewer under this tool's call.
pub(crate) fn viewer_meta() -> Value {
    json!({"ui": {"resourceUri": VIEWER_URI}})
}

/// The tool set: the device and slicer reads, the CAD tools, `slice_model`, the print requests and decisions, the
/// filament tools, the feedback tools and the memory of the physical world. See the module docs for which capability each one needs.
pub fn standard_registry(deps: ToolDeps) -> ToolRegistry {
    let mut r = ToolRegistry::new();
    let tools: Vec<Arc<dyn crate::Tool>> = vec![
        Arc::new(briefing::PhysicalBriefing::new(&deps)),
        Arc::new(devices::ListDevices::new(&deps)),
        Arc::new(devices::PrinterStatus::new(&deps)),
        Arc::new(devices::PrinterSnapshot::new(&deps)),
        Arc::new(time_lapse::ExportTimeLapse::new(&deps)),
        Arc::new(print::QueueStatus::new(&deps)),
        Arc::new(show::ShowCard::new(&deps)),
        Arc::new(devices::ListFilament::new(&deps)),
        Arc::new(slice::ListPresets::new(&deps)),
        Arc::new(cad::CadBuild::new(&deps)),
        Arc::new(cad::CadInspect::new(&deps)),
        Arc::new(cad::CadLook::new(&deps)),
        Arc::new(slice::SliceModel::new(&deps)),
        Arc::new(print::FilePrintRequest::new(&deps)),
        Arc::new(manage::StartPrint::new(&deps)),
        Arc::new(manage::UnschedulePrint::new(&deps)),
        Arc::new(manage::CancelPrint::new(&deps)),
        Arc::new(manage::ReorderQueue::new(&deps)),
        Arc::new(manage::RemoveFromQueue::new(&deps)),
        Arc::new(filament::AddSpoolTool::new(&deps)),
        Arc::new(filament::LoadSpool::new(&deps)),
        Arc::new(filament::SetSpoolWeight::new(&deps)),
        Arc::new(filament::SpoolHistoryTool::new(&deps)),
        Arc::new(filament::RemoveSpool::new(&deps)),
        Arc::new(preview::PreviewData::new(&deps)),
        Arc::new(feedback::FileFeedback::new(&deps)),
        Arc::new(feedback::ListFeedback::new(&deps)),
        Arc::new(memory::RecordObservation::new(&deps)),
        Arc::new(memory::RecallObservations::new(&deps)),
        Arc::new(sims::ListSimulators::new(&deps)),
        Arc::new(sims::SimulatorInfo::new(&deps)),
        Arc::new(sims::InstallSimulator::new(&deps)),
        Arc::new(sims::UninstallSimulator::new(&deps)),
        Arc::new(sims::RunSimulation::new(&deps)),
        Arc::new(sims::SimulationStatus::new(&deps)),
        Arc::new(sims::CancelSimulation::new(&deps)),
        Arc::new(sims::CleanSimulatorCache::new(&deps)),
        Arc::new(simulation_card::ShowSimulation::new(&deps)),
    ];
    for t in tools {
        r.register(t).expect("the standard tool names are unique");
    }
    if let Some(t) = summary::RecordPrintSummary::new(&deps) {
        r.register(Arc::new(t))
            .expect("the standard tool names are unique");
    }
    r
}

pub(crate) fn parse_input<T: DeserializeOwned>(tool: &str, input: Value) -> Result<T, ToolError> {
    serde_json::from_value(input).map_err(|e| {
        ToolError::InvalidInput(format!(
            "The input to `{tool}` could not be read: {e}. Check the field names and types against the \
             tool's input schema."
        ))
    })
}

/// Settings and overrides arrive as a JSON object; models often send numbers and booleans. Accept scalars and
/// turn them into the strings the slicer and the print summary use.
pub(crate) fn stringify_map(
    what: &str,
    map: BTreeMap<String, Value>,
) -> Result<BTreeMap<String, String>, ToolError> {
    map.into_iter()
        .map(|(k, v)| match v {
            Value::String(s) => Ok((k, s)),
            Value::Number(n) => Ok((k, n.to_string())),
            Value::Bool(b) => Ok((k, b.to_string())),
            _ => Err(ToolError::InvalidInput(format!(
                "`{what}.{k}` must be a string, number or true/false."
            ))),
        })
        .collect()
}

pub(crate) fn blob_view(b: &BlobRef) -> Value {
    json!({"sha256": b.sha256, "size_bytes": b.size, "name": b.name})
}

pub(crate) fn is_sha256(s: &str) -> bool {
    s.len() == 64 && s.bytes().all(|b| b.is_ascii_hexdigit())
}

pub(crate) fn failed<E: std::fmt::Display>(what: &str, e: E) -> ToolError {
    ToolError::Failed(format!("{what}: {e}"))
}

#[cfg(test)]
mod tests {
    use crate::ToolError;
    use crate::testkit::*;
    use physical_types::permissions::{Capability, PermissionMode};

    /// Every standard tool and the capability it must need, in name order. A new tool must be added here on purpose.
    const EXPECTED: [(&str, Capability); 38] = [
        ("add_spool", Capability::ManageFilament),
        ("cad_build", Capability::RunCad),
        ("cad_inspect", Capability::RunCad),
        ("cad_look", Capability::RunCad),
        ("cancel_print", Capability::StartPrint),
        ("cancel_simulation", Capability::Simulate),
        ("clean_simulator_cache", Capability::Simulate),
        ("export_time_lapse", Capability::Camera),
        ("file_feedback", Capability::Feedback),
        ("file_print_request", Capability::RequestPrint),
        ("install_simulator", Capability::Simulate),
        ("list_devices", Capability::ReadDevices),
        ("list_feedback", Capability::Feedback),
        ("list_filament", Capability::ReadDevices),
        ("list_presets", Capability::ReadDevices),
        ("list_simulators", Capability::ReadWorkspace),
        ("load_spool", Capability::ManageFilament),
        ("physical_briefing", Capability::ReadWorkspace),
        ("preview_data", Capability::ReadWorkspace),
        ("printer_snapshot", Capability::Camera),
        ("printer_status", Capability::ReadDevices),
        ("queue_status", Capability::ReadDevices),
        ("recall_observations", Capability::Memory),
        ("record_observation", Capability::Memory),
        ("remove_from_queue", Capability::RequestPrint),
        ("remove_spool", Capability::ManageFilament),
        ("reorder_queue", Capability::RequestPrint),
        ("run_simulation", Capability::Simulate),
        ("set_spool_weight", Capability::ManageFilament),
        ("show_card", Capability::ReadDevices),
        ("show_simulation", Capability::ReadWorkspace),
        ("simulation_status", Capability::ReadWorkspace),
        ("simulator_info", Capability::ReadWorkspace),
        ("slice_model", Capability::Slice),
        ("spool_history", Capability::ReadDevices),
        ("start_print", Capability::StartPrint),
        ("uninstall_simulator", Capability::Simulate),
        ("unschedule_print", Capability::RequestPrint),
    ];

    #[test]
    fn the_tool_set_is_exactly_the_expected_one() {
        let r = Fixture::new().registry();
        let got: Vec<(String, Capability)> = r
            .tools()
            .map(|t| (t.name().to_string(), t.capability()))
            .collect();
        let want: Vec<(String, Capability)> =
            EXPECTED.iter().map(|(n, c)| (n.to_string(), *c)).collect();
        assert_eq!(got, want);
    }

    #[test]
    fn only_the_start_and_cancel_tools_need_start_print() {
        let r = Fixture::new().registry();
        let names = |cap: Capability| -> Vec<String> {
            r.tools()
                .filter(|t| t.capability() == cap)
                .map(|t| t.name().to_string())
                .collect()
        };
        assert_eq!(
            names(Capability::StartPrint),
            ["cancel_print", "start_print"]
        );
        assert_eq!(
            names(Capability::RequestPrint),
            [
                "file_print_request",
                "remove_from_queue",
                "reorder_queue",
                "unschedule_print"
            ]
        );
    }

    #[test]
    fn the_read_only_tools_say_so() {
        let r = Fixture::new().registry();
        for name in [
            "list_devices",
            "printer_status",
            "queue_status",
            "list_filament",
            "spool_history",
            "list_presets",
            "cad_inspect",
            "cad_look",
            "show_card",
            "show_simulation",
            "list_simulators",
            "simulator_info",
            "simulation_status",
        ] {
            let t = r.get(name).unwrap();
            assert_eq!(
                t.annotations(),
                Some(serde_json::json!({"readOnlyHint": true})),
                "{name}"
            );
        }
        assert!(r.get("slice_model").unwrap().annotations().is_none());
        for name in ["install_simulator", "run_simulation"] {
            assert!(r.get(name).unwrap().annotations().is_none(), "{name}");
        }
        for name in [
            "start_print",
            "cancel_print",
            "uninstall_simulator",
            "cancel_simulation",
            "clean_simulator_cache",
        ] {
            assert_eq!(
                r.get(name).unwrap().annotations(),
                Some(serde_json::json!({"destructiveHint": true, "readOnlyHint": false})),
                "{name}"
            );
        }
    }

    /// Every tool with a card adds one to the chat on each call, so only the print request and the two `show_` tools
    /// (called when there is something for the person to see) have one.
    #[test]
    fn only_the_print_request_and_the_show_tools_draw_a_card() {
        let listed = Fixture::new().registry().describe();
        let with_card: Vec<&str> = listed
            .iter()
            .filter(|t| {
                t["_meta"]["ui"]["resourceUri"] == "ui://physical/viewer"
                    && t["_meta"]["ui"]["visibility"] != serde_json::json!(["app"])
            })
            .map(|t| t["name"].as_str().unwrap())
            .collect();
        assert_eq!(
            with_card,
            ["file_print_request", "show_card", "show_simulation"]
        );
    }

    /// Reading, designing, slicing, filing and filament work never cancels, reorders or starts anything
    /// at the print service.
    #[tokio::test]
    async fn agent_tools_that_do_not_decide_never_touch_a_print() {
        let f = Fixture::new();
        let r = f.registry();
        let ctx = f.ctx(PermissionMode::Plan);
        for name in [
            "list_devices",
            "printer_status",
            "queue_status",
            "list_filament",
            "list_presets",
            "slice_model",
            "file_print_request",
            "cad_build",
            "cad_inspect",
            "cad_look",
            "add_spool",
        ] {
            r.invoke(&ctx, name, sample_input(&f, name))
                .await
                .unwrap_or_else(|e| panic!("{name}: {e}"));
        }
        let calls = f.printing.called();
        for call in &calls {
            assert!(
                !(call.starts_with("start_")
                    || call.starts_with("schedule")
                    || call.starts_with("cancel")
                    || call.starts_with("reorder")),
                "a read or design tool made the person's call `{call}`"
            );
        }
        assert_eq!(calls, vec!["add_spool".to_string()]);
    }

    fn side_effects(f: &Fixture) -> (usize, usize, usize) {
        (
            f.slicer.seen.lock().unwrap().len(),
            f.printing.filed.lock().unwrap().len(),
            f.printing.called().len(),
        )
    }

    /// Every tool in every mode: granted tools run; the others are refused with a message that names the mode and
    /// the capability, and have no effect. `start_print` and `cancel_print` are granted by no mode.
    #[tokio::test]
    async fn permission_matrix_for_every_tool_and_mode() {
        for mode in [
            PermissionMode::Ask,
            PermissionMode::Design,
            PermissionMode::Plan,
        ] {
            for (name, cap) in EXPECTED {
                let f = Fixture::new();
                f.seed();
                let r = f.registry();
                let before = side_effects(&f);
                let result = r.invoke(&f.ctx(mode), name, sample_input(&f, name)).await;
                let granted = mode.capabilities().contains(&cap);
                // A granted tool that refuses its sample on purpose (an install that is already there, a cancel of
                // a run that does not exist) must refuse with its own error, not with a permission refusal.
                const REFUSES_SAMPLE: [&str; 3] =
                    ["install_simulator", "cancel_simulation", "show_simulation"];
                // The expectations behind the matrix, spelled out.
                let expected = match (mode, cap) {
                    (
                        _,
                        Capability::ReadDevices
                        | Capability::ReadWorkspace
                        | Capability::Feedback
                        | Capability::Memory,
                    ) => true,
                    (_, Capability::Camera) => false,
                    (PermissionMode::Ask, _) => false,
                    (PermissionMode::Design, Capability::RequestPrint | Capability::StartPrint) => {
                        false
                    }
                    (PermissionMode::Design, _) => true,
                    (PermissionMode::Plan, Capability::StartPrint) => false,
                    (PermissionMode::Plan, _) => true,
                };
                assert_eq!(granted, expected, "{mode:?} {name}");
                if granted && REFUSES_SAMPLE.contains(&name) {
                    assert!(
                        matches!(&result, Err(ToolError::InvalidInput(_))),
                        "{mode:?} {name}: {result:?}"
                    );
                } else if granted {
                    assert!(result.is_ok(), "{mode:?} {name}: {result:?}");
                } else {
                    let mode_name = serde_json::to_value(mode).unwrap();
                    assert!(
                        matches!(&result, Err(ToolError::Denied(m))
                            if m.contains(&format!("`{}`", serde_json::to_value(cap).unwrap().as_str().unwrap()))
                                && m.contains(mode_name.as_str().unwrap())),
                        "{mode:?} {name}: {result:?}"
                    );
                    assert_eq!(side_effects(&f), before, "{mode:?} {name} must not run");
                }
            }
        }
    }

    #[tokio::test]
    async fn the_camera_is_granted_only_by_the_config_extra() {
        let f = Fixture::new();
        f.seed();
        let r = f.registry();
        let input = sample_input(&f, "printer_snapshot");
        let denied = r
            .invoke(
                &f.ctx(PermissionMode::Plan),
                "printer_snapshot",
                input.clone(),
            )
            .await
            .unwrap_err();
        assert!(
            matches!(&denied, ToolError::Denied(m) if m.contains("`camera`") && m.contains("plan")),
            "{denied:?}"
        );
        let mut ctx = f.ctx(PermissionMode::Ask);
        ctx.permissions.extra.insert(Capability::Camera);
        let out = r.invoke(&ctx, "printer_snapshot", input).await.unwrap();
        assert_eq!(out["image"]["mime_type"], "image/jpeg");
        assert_eq!(out["size_bytes"], 4);
        assert_eq!(out["device_id"], "dev_one");
    }

    #[tokio::test]
    async fn start_print_is_granted_only_by_the_config_extra() {
        let f = Fixture::new();
        f.seed();
        let r = f.registry();
        let mut ctx = f.ctx(PermissionMode::Plan);
        ctx.permissions.extra.insert(Capability::StartPrint);
        let input = sample_input(&f, "start_print");
        r.invoke(&ctx, "start_print", input).await.unwrap();
        assert_eq!(
            f.printing.called().last().map(String::as_str),
            Some(
                format!(
                    "start_request:{}:bed=true:filament=true:level=false",
                    sample_input(&f, "start_print")["request_id"]
                        .as_str()
                        .unwrap()
                )
                .as_str()
            )
        );
    }
}
