//! `physical_briefing`: the full briefing for physical work (`briefing.md`).
//!
//! The server's MCP `instructions` stay one short paragraph, because every session with this server attached
//! carries them, coding threads included. The briefing itself is only read by an agent the person asked for
//! physical work, which the instructions tell it to call first.

use super::ToolDeps;
use crate::{Tool, ToolContext, ToolError};
use async_trait::async_trait;
use physical_types::permissions::Capability;
use serde_json::{Value, json};

/// The text agents get. The source is `physical-tools/server/briefing.md`; the reasons are in
/// `docs/agents.md`.
pub const BRIEFING: &str = include_str!("../../../../briefing.md");

/// Added only when the person turned on `[print_log] agent_summary`. `{model}` is the model they chose.
const SUMMARIES: &str = include_str!("../../../../briefing-summaries.md");

/// Added only when the person lets agents see the print photos.
const PHOTOS: &str = "
PRINT PHOTOS (the person lets you see them)
The camera's photos of a print are in `photos/`, in the folder ending in `_<request id>` inside {folder}.
`after-print.jpg` is the one after the print. Open them only when the person asks about that print, and only the
few that help. They show the person's printer and room: do not copy them into a project, git, a pull request or
an upload unless the person asks. A photo does not tell you that the bed is clear or the part is good.
";

pub struct PhysicalBriefing {
    text: String,
}

impl PhysicalBriefing {
    /// Without `agent_summary_model` the briefing is exactly `briefing.md`: nothing about summaries or measuring, so
    /// no agent spends a token on it.
    pub(super) fn new(deps: &ToolDeps) -> Self {
        let mut text = BRIEFING.to_string();
        let folder = deps.print_log.as_ref().and_then(|log| log.folder());
        if let (Some(model), Some(folder)) = (&deps.agent_summary_model, folder) {
            text += &SUMMARIES
                .replace("{model}", model)
                .replace("{folder}", &folder.display().to_string());
        }
        if let (true, Some(folder)) = (deps.show_photos_to_agent, folder) {
            text += &PHOTOS.replace("{folder}", &folder.display().to_string());
        }
        Self { text }
    }
}

#[async_trait]
impl Tool for PhysicalBriefing {
    fn name(&self) -> &str {
        "physical_briefing"
    }

    fn description(&self) -> &str {
        "Read this before any physical work in a thread (designing a part, slicing, printing, filament): how to \
         work with the project, where files go, design rules, and how print requests and approvals work. \
         Returns plain text."
    }

    fn input_schema(&self) -> Value {
        json!({"type": "object", "properties": {}, "additionalProperties": false})
    }

    fn capability(&self) -> Capability {
        Capability::ReadWorkspace
    }

    fn annotations(&self) -> Option<Value> {
        Some(json!({"readOnlyHint": true}))
    }

    async fn call(&self, _ctx: &ToolContext, _input: Value) -> Result<Value, ToolError> {
        Ok(Value::String(self.text.clone()))
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::testkit::*;
    use physical_types::permissions::PermissionMode;

    async fn briefing(model: Option<&str>) -> String {
        let f = Fixture::new();
        let mut deps = f.deps();
        deps.agent_summary_model = model.map(String::from);
        deps.print_log = Some(std::sync::Arc::new(
            crate::PrintLog::new(f.dir.path().join("log.jsonl"))
                .with_folder(f.dir.path().join("prints")),
        ));
        let r = crate::standard_registry(deps);
        let out = r
            .invoke(&f.ctx(PermissionMode::Plan), "physical_briefing", json!({}))
            .await
            .unwrap();
        out.as_str().unwrap().to_string()
    }

    /// The default costs nothing: not a word about summaries or about asking the person to measure.
    #[tokio::test]
    async fn without_the_flag_the_briefing_is_exactly_the_base_text() {
        let text = briefing(None).await;
        assert_eq!(text, BRIEFING);
        assert!(!text.contains("record_print_summary") && !text.contains("sub-agent"));
    }

    #[tokio::test]
    async fn with_the_flag_the_briefing_names_the_model_and_limits_asking_to_measure() {
        let text = briefing(Some("haiku")).await;
        assert!(text.starts_with(BRIEFING));
        assert!(text.contains("model `haiku`") && !text.contains("{model}"));
        assert!(text.contains("record_print_summary"));
        for rule in [
            "only when their request is about how the real part differs",
            "never before the print has ended",
            "Never hold up other",
            "do not ask again",
        ] {
            assert!(text.to_lowercase().contains(&rule.to_lowercase()), "{rule}");
        }
    }
}
