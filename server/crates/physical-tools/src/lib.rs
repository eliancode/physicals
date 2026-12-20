//! The agent tool layer: the tools the agents may call, the permission check at each call, and the one MCP
//! endpoint (`/mcp`) that T3 Code connects to.
//!
//! - [`ToolRegistry`] is the enforcement point: every tool call goes through [`ToolRegistry::invoke`].
//! - [`mcp_router`] serves the registry over MCP (tools and, later, resources).
//! - [`standard_registry`] builds the tool set. Filing a print request needs `request_print`;
//!   reordering and removing queued requests use the same capability. `start_print` and `cancel_print`
//!   need `start_print`, which no mode grants: it is only in the config's `extra` list, and the harness is meant to
//!   set those two tools to ask every time, so the person approves each call.
//!
//! Agents name files by absolute path. [`ToolContext::roots`] says which folders on this machine those paths may
//! point into; anything else is refused.

use async_trait::async_trait;
use physical_types::permissions::{AutoPermissions, Capability};
use std::path::PathBuf;

mod callback;
mod card;
mod mcp;
mod print_log;
mod queue;
mod registry;
mod tools;
mod validate;
mod workspace;
mod world;

#[cfg(test)]
mod testkit;

pub use callback::PrintCallbacks;
pub use card::card_router;
pub use mcp::{McpResource, mcp_router};
pub use print_log::{
    AFTER_PRINT_PHOTO, CameOut, JoinedPrint, Measurement, OutcomeRecord, PrintLog, PrintLogEntry,
    PrintOutcome, PrintRecord, SummaryRecord,
};
pub use registry::ToolRegistry;
pub use tools::{CadConfig, InstallJobs, SimsDeps, ToolDeps, ViewerApp, standard_registry};
pub use world::{Observation, ObservationKind, ObservedBy, WorldLog};

/// Why a scheduled start was dropped when the person called it off. Anything else that drops one is news to them.
pub const UNSCHEDULED_BY_PERSON: &str = "the person called it off";

#[derive(Debug, thiserror::Error)]
pub enum ToolError {
    /// The server's permission mode does not grant the tool's capability (the message says how to change it).
    #[error("permission denied: {0}")]
    Denied(String),
    #[error("{0}")]
    Failed(String),
    /// No tool by that name (the message lists the tools that exist).
    #[error("{0}")]
    UnknownTool(String),
    /// The input does not match the tool's schema or is otherwise unusable (the message says what to fix).
    #[error("{0}")]
    InvalidInput(String),
}

#[derive(Clone, Debug)]
pub struct ToolContext {
    /// What the server grants, from its config.
    pub permissions: AutoPermissions,
    /// Folders on this machine the tools may read and write. A path must be absolute and resolve inside one.
    pub roots: Vec<PathBuf>,
}

#[async_trait]
pub trait Tool: Send + Sync {
    fn name(&self) -> &str;
    fn description(&self) -> &str;
    /// JSON Schema of the input.
    fn input_schema(&self) -> serde_json::Value;
    /// What the call needs. Checked against the server's permissions before `call` runs.
    fn capability(&self) -> Capability;
    /// MCP tool annotations (for example `{"readOnlyHint": true}`), listed with the tool. `None` sends none.
    fn annotations(&self) -> Option<serde_json::Value> {
        None
    }
    /// MCP `_meta` for the tool, listed with it. `None` sends none.
    fn meta(&self) -> Option<serde_json::Value> {
        None
    }
    async fn call(
        &self,
        ctx: &ToolContext,
        input: serde_json::Value,
    ) -> Result<serde_json::Value, ToolError>;
}
