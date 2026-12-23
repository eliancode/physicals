//! Arranging the print queue and starting or cancelling prints.
//!
//! - `reorder_queue`, `remove_from_queue` and `unschedule_print` need `RequestPrint` (Plan grants it). None of them
//!   can make a printer move, or stop one.
//! - `start_print` and `cancel_print` need `StartPrint`. No mode grants it; the config's `extra`
//!   must list it, and T3 Code asks the person to approve each call. Starting, now or later, also takes the
//!   person's word that the bed is clear and the filament is loaded, passed as two booleans that must both be true.

use super::{ToolDeps, parse_input};
use crate::queue::{local_time, parse_time, places};
use crate::{Tool, ToolContext, ToolError};
use async_trait::async_trait;
use physical_printing::{PrintError, PrintService, validate_schedule_time};
use physical_types::event::Actor;
use physical_types::permissions::Capability;
use physical_types::printing::{PrintRequest, PrintRequestState};
use physical_types::{DeviceId, PrintRequestId, Ts};
use serde::Deserialize;
use serde_json::{Value, json};
use std::sync::Arc;

/// Map a print-service error to what the agent should read.
pub(super) fn print_error(what: &str, e: PrintError) -> ToolError {
    match e {
        PrintError::Refused(why) => {
            ToolError::Failed(format!("{what} was refused: {why}. Nothing was printed."))
        }
        PrintError::NotFound(what) => ToolError::InvalidInput(format!(
            "There is no such thing: {what}. Check the id with `queue_status`."
        )),
        PrintError::Other(msg) => ToolError::Failed(format!("{what} failed: {msg}")),
    }
}

pub(super) async fn request_or_explain(
    printing: &dyn PrintService,
    id: &PrintRequestId,
) -> Result<PrintRequest, ToolError> {
    printing.get(id).await.map_err(|e| match e {
        PrintError::NotFound(_) => ToolError::InvalidInput(format!(
            "There is no print request `{id}`. Use the `request_id` that `file_print_request` returned, or \
             `queue_status` to list them."
        )),
        other => print_error("Reading the request", other),
    })
}

/// The place of a queued request on its printer (1 = next).
pub(super) async fn place_of(
    printing: &dyn PrintService,
    id: &PrintRequestId,
) -> Result<Option<usize>, ToolError> {
    let view = printing
        .queue()
        .await
        .map_err(|e| print_error("Reading the queue", e))?;
    Ok(places(&view.queue)
        .find(|(queued, _)| &queued.id == id)
        .map(|(_, place)| place))
}

/// `queued`, `running`, ...: a state as the agent sees it.
fn state_name(state: PrintRequestState) -> String {
    serde_json::to_value(state)
        .ok()
        .and_then(|v| v.as_str().map(String::from))
        .unwrap_or_default()
}

pub struct UnschedulePrint {
    printing: Arc<dyn PrintService>,
}

impl UnschedulePrint {
    pub(super) fn new(deps: &ToolDeps) -> Self {
        Self {
            printing: deps.printing.clone(),
        }
    }
}

#[derive(Deserialize)]
struct DeviceInput {
    device_id: String,
}

#[async_trait]
impl Tool for UnschedulePrint {
    fn name(&self) -> &str {
        "unschedule_print"
    }
    fn description(&self) -> &str {
        "Call off a printer's scheduled start (set with `start_print` and `not_before`). The request stays in the \
         queue and nothing starts. Use it when the person says not to print at that time after all."
    }
    fn input_schema(&self) -> Value {
        json!({
            "type": "object",
            "required": ["device_id"],
            "properties": {
                "device_id": {"type": "string", "description": "The printer's id from `list_devices`."}
            },
            "additionalProperties": false
        })
    }
    fn capability(&self) -> Capability {
        Capability::RequestPrint
    }
    async fn call(&self, _ctx: &ToolContext, input: Value) -> Result<Value, ToolError> {
        let input: DeviceInput = parse_input(self.name(), input)?;
        let device = DeviceId::from(input.device_id.trim());
        let dropped = self
            .printing
            .unschedule_start(&device, crate::UNSCHEDULED_BY_PERSON)
            .await
            .map_err(|e| print_error("Calling off the scheduled start", e))?;
        Ok(json!({
            "ok": true,
            "called_off": dropped.as_ref().map(|s| json!({"request_id": s.request_id, "was_for": local_time(s.at)})),
            "viewer": {"kind": "queue"},
            "message": if dropped.is_some() {
                "Called off. The request is still in the queue."
            } else {
                "Nothing was scheduled on that printer."
            },
        }))
    }
}

// ---- start and cancel ---------------------------------------------------------------------------------------

pub struct StartPrint {
    printing: Arc<dyn PrintService>,
}

impl StartPrint {
    pub(super) fn new(deps: &ToolDeps) -> Self {
        Self {
            printing: deps.printing.clone(),
        }
    }

    /// A start that did not happen leaves the request queued. After a cancellation, or when the printer did not
    /// answer the start, it is not.
    async fn start_error(&self, what: &str, id: &PrintRequestId, error: PrintError) -> ToolError {
        let (how, why) = match error {
            PrintError::Refused(why) => ("was refused", why),
            PrintError::Other(why) => ("failed", why),
            missing => return print_error(what, missing),
        };
        {
            let queued = self
                .printing
                .get(id)
                .await
                .is_ok_and(|r| r.state == PrintRequestState::Queued);
            let status = if queued {
                "Nothing was started. The request is still in the queue, so do not file it again; starting it again \
                 needs the person to confirm the bed again."
            } else {
                "Check its current state with `queue_status`."
            };
            ToolError::Failed(format!("{what} {how}: {why}. {status}"))
        }
    }
}

#[derive(Deserialize)]
struct StartInput {
    request_id: String,
    bed_clear: bool,
    filament_loaded: bool,
    #[serde(default)]
    level_bed: bool,
    #[serde(default)]
    not_before: Option<String>,
}

#[async_trait]
impl Tool for StartPrint {
    fn name(&self) -> &str {
        "start_print"
    }
    fn description(&self) -> &str {
        "Start a REAL print on a real printer, now or at a later time. Only call it when the person has asked you \
         to print this request ('print it', 'bed is clear, next one'). T3 Code asks the person to approve the \
         call; their approval confirms that the print bed is clear and the right filament is loaded. Set \
         `bed_clear` and `filament_loaded` to true only when the person has told you so; both must be true or \
         nothing starts. If the person says the bed is clear but not to print before some time ('start it at 7'), \
         pass `not_before`: the server starts it then, by itself. It starts ahead of anything else queued. `level_bed` makes the printer level its bed first \
         (default false). The server sends nothing back when the print ends: do not poll or wait for it."
    }
    fn input_schema(&self) -> Value {
        json!({
            "type": "object",
            "required": ["request_id", "bed_clear", "filament_loaded"],
            "properties": {
                "request_id": {"type": "string", "description": "The `request_id` from `file_print_request`."},
                "bed_clear": {"type": "boolean", "description": "Must be true: the person confirmed the print bed is clear."},
                "filament_loaded": {"type": "boolean", "description": "Must be true: the person confirmed the filament for this print is loaded."},
                "level_bed": {"type": "boolean", "description": "Optional: level the bed before printing. Default false."},
                "not_before": {"type": "string", "description": "Optional: do not start before this time, at most 48 h ahead, as RFC 3339 with offset, e.g. `2026-12-11T07:00:00+01:00` (`queue_status` gives `now` in the same form)."}
            },
            "additionalProperties": false
        })
    }
    fn capability(&self) -> Capability {
        Capability::StartPrint
    }
    fn annotations(&self) -> Option<Value> {
        Some(json!({"destructiveHint": true, "readOnlyHint": false}))
    }
    async fn call(&self, _ctx: &ToolContext, input: Value) -> Result<Value, ToolError> {
        let input: StartInput = parse_input(self.name(), input)?;
        if !(input.bed_clear && input.filament_loaded) {
            return Err(ToolError::InvalidInput(
                "Starting a print needs the person to confirm both things: `bed_clear` and \
                 `filament_loaded` must be true. Ask the person to confirm the print bed is clear and the right \
                 filament is loaded, then call again. Nothing was started."
                    .into(),
            ));
        }
        let at = match input.not_before.as_deref().map(str::trim) {
            None => None,
            Some(text) => {
                let at = parse_time(text).ok_or_else(|| {
                    ToolError::InvalidInput(format!(
                        "`not_before` is `{text}`, which is not a time with an offset like \
                         `2026-12-11T07:00:00+01:00`. Nothing was started."
                    ))
                })?;
                let now = Ts::now();
                validate_schedule_time(at, now).map_err(|e| {
                    ToolError::InvalidInput(format!(
                        "Invalid `not_before`: {e} (it is {} now). Nothing was started.",
                        local_time(now)
                    ))
                })?;
                Some(at)
            }
        };
        let id = PrintRequestId::from(input.request_id.trim());
        let req = request_or_explain(self.printing.as_ref(), &id).await?;
        if req.state != PrintRequestState::Queued {
            return Err(ToolError::InvalidInput(format!(
                "`{id}` is {} and cannot be started. Only a print that waits in the queue can be. Check its state \
                 with `queue_status`.",
                state_name(req.state)
            )));
        }

        if let Some(at) = at {
            let start = match self
                .printing
                .schedule_start(
                    &id,
                    at,
                    input.bed_clear,
                    input.filament_loaded,
                    input.level_bed,
                )
                .await
            {
                Ok(start) => start,
                Err(e) => {
                    return Err(self.start_error("Scheduling the print", &id, e).await);
                }
            };
            return Ok(json!({
                "ok": true,
                "request_id": id,
                "state": PrintRequestState::Queued,
                "device_id": start.device_id,
                "scheduled_for": local_time(start.at),
                "viewer": {"kind": "queue"},
                "message": "Scheduled, not started. The server starts it at that time by itself. It is dropped if \
                            the printer is used before then or cannot start within 15 minutes of it. Tell the \
                            person the time and that the bed must stay clear until then.",
            }));
        }

        let started = match self
            .printing
            .start_request(&id, input.bed_clear, input.filament_loaded, input.level_bed)
            .await
        {
            Ok(started) => started,
            Err(e) => {
                return Err(self.start_error("Starting the print", &id, e).await);
            }
        };

        Ok(json!({
            "ok": true,
            "request_id": started.id,
            "state": started.state,
            "device_id": started.device_id,
            "viewer": {"kind": "queue"},
            "message": "The print was sent to its printer. It is not finished. Do not poll or wait for it: tell the \
                        person it is running and end your turn. Check `queue_status` when they next ask.",
        }))
    }
}

pub struct CancelPrint {
    printing: Arc<dyn PrintService>,
}

impl CancelPrint {
    pub(super) fn new(deps: &ToolDeps) -> Self {
        Self {
            printing: deps.printing.clone(),
        }
    }
}

#[derive(Deserialize)]
struct RequestIdInput {
    request_id: String,
}

/// `{spool_id}`, shared by the filament tools.
#[derive(Deserialize)]
pub(super) struct SpoolIdInput {
    pub spool_id: String,
}

#[async_trait]
impl Tool for CancelPrint {
    fn name(&self) -> &str {
        "cancel_print"
    }
    fn description(&self) -> &str {
        "Stop a running print. For one that still waits in the queue use `remove_from_queue`, which needs no approval. \
         Use this only when the person asks you to stop or cancel it. T3 Code asks the person to approve the call. The request ends as cancelled; \
         tell the person immediately if the printer did not confirm the stop. A finished print cannot be cancelled."
    }
    fn input_schema(&self) -> Value {
        json!({
            "type": "object",
            "required": ["request_id"],
            "properties": {
                "request_id": {"type": "string", "description": "The `request_id` of the print to stop."}
            },
            "additionalProperties": false
        })
    }
    fn capability(&self) -> Capability {
        Capability::StartPrint
    }
    fn annotations(&self) -> Option<Value> {
        Some(json!({"destructiveHint": true, "readOnlyHint": false}))
    }
    async fn call(&self, _ctx: &ToolContext, input: Value) -> Result<Value, ToolError> {
        let input: RequestIdInput = parse_input(self.name(), input)?;
        let id = PrintRequestId::from(input.request_id.trim());
        // The person approves every call of this tool, so the cancel is theirs; the print manager only lets an
        // agent on its own take out what has not started.
        let req = self
            .printing
            .cancel(&id, Actor::Person)
            .await
            .map_err(|e| print_error("Cancelling the print", e))?;
        let message = match &req.reason {
            Some(reason) => format!(
                "Request cancelled: {reason}. Tell the person now and record it in the part's log."
            ),
            None => "The request was cancelled. Tell the person, and record it in the part's log."
                .into(),
        };
        Ok(json!({
            "ok": true,
            "request_id": req.id,
            "state": req.state,
            "reason": req.reason,
            "message": message,
        }))
    }
}

// ---- the queue ---------------------------------------------------------------------------------------

pub struct ReorderQueue {
    printing: Arc<dyn PrintService>,
}

impl ReorderQueue {
    pub(super) fn new(deps: &ToolDeps) -> Self {
        Self {
            printing: deps.printing.clone(),
        }
    }
}

#[derive(Deserialize)]
struct OrderInput {
    order: Vec<String>,
}

#[async_trait]
impl Tool for ReorderQueue {
    fn name(&self) -> &str {
        "reorder_queue"
    }
    fn description(&self) -> &str {
        "Change the print order of the queue. Give `order`: the request ids in the order they should print, \
         first to print first, using the ids `queue_status` shows. Only do this when the person asks for a \
         different order. Returns the queue after the change."
    }
    fn input_schema(&self) -> Value {
        json!({
            "type": "object",
            "required": ["order"],
            "properties": {
                "order": {
                    "type": "array",
                    "minItems": 1,
                    "items": {"type": "string"},
                    "description": "Request ids in print order, first to print first. No repeats."
                }
            },
            "additionalProperties": false
        })
    }
    fn capability(&self) -> Capability {
        Capability::RequestPrint
    }
    async fn call(&self, _ctx: &ToolContext, input: Value) -> Result<Value, ToolError> {
        let input: OrderInput = parse_input(self.name(), input)?;
        let ids: Vec<PrintRequestId> = input
            .order
            .iter()
            .map(|s| PrintRequestId::from(s.trim()))
            .collect();
        let mut seen = std::collections::BTreeSet::new();
        if let Some(dup) = ids.iter().find(|id| !seen.insert(id.to_string())) {
            return Err(ToolError::InvalidInput(format!(
                "`{dup}` is listed twice in `order`. List each request once."
            )));
        }
        self.printing
            .reorder(ids)
            .await
            .map_err(|e| print_error("Reordering the queue", e))?;
        let queue = self
            .printing
            .queue()
            .await
            .map_err(|e| print_error("Reading the queue", e))?;
        Ok(json!({
            "ok": true,
            "queue": queue_list(&queue.queue),
        }))
    }
}

pub struct RemoveFromQueue {
    printing: Arc<dyn PrintService>,
}

impl RemoveFromQueue {
    pub(super) fn new(deps: &ToolDeps) -> Self {
        Self {
            printing: deps.printing.clone(),
        }
    }
}

#[derive(Deserialize)]
struct RemoveInput {
    request_id: String,
}

#[async_trait]
impl Tool for RemoveFromQueue {
    fn name(&self) -> &str {
        "remove_from_queue"
    }
    fn description(&self) -> &str {
        "Take a print out of the queue, whoever filed it, and call off its scheduled start if it has one. \
         Use it when the person wants a print gone from the queue, or when a queued print of your own is wrong or out of \
         date (then file the corrected one). No approval is asked. It never stops a running print (that is `cancel_print`), and it cannot be \
         undone: to print it after all, file it again. Returns the queue \
         after the change."
    }
    fn input_schema(&self) -> Value {
        json!({
            "type": "object",
            "required": ["request_id"],
            "properties": {
                "request_id": {"type": "string", "description": "The `request_id` of the queued print, as `queue_status` shows it."}
            },
            "additionalProperties": false
        })
    }
    fn capability(&self) -> Capability {
        Capability::RequestPrint
    }
    fn annotations(&self) -> Option<Value> {
        Some(json!({"destructiveHint": true, "readOnlyHint": false}))
    }
    async fn call(&self, _ctx: &ToolContext, input: Value) -> Result<Value, ToolError> {
        let input: RemoveInput = parse_input(self.name(), input)?;
        let id = PrintRequestId::from(input.request_id.trim());
        let req = request_or_explain(self.printing.as_ref(), &id).await?;
        let instead = match req.state {
            PrintRequestState::Queued => None,
            PrintRequestState::Armed | PrintRequestState::Running => {
                Some("is already printing. Only `cancel_print` stops it, when the person asks")
            }
            _ => Some("is not in the queue any more"),
        };
        if let Some(instead) = instead {
            return Err(ToolError::InvalidInput(format!("`{id}` {instead}.")));
        }
        let removed = self
            .printing
            .remove_from_queue(&id, Actor::Agent)
            .await
            .map_err(|e| print_error("Removing the print from the queue", e))?;
        let queue = self
            .printing
            .queue()
            .await
            .map_err(|e| print_error("Reading the queue", e))?;
        Ok(json!({
            "ok": true,
            "request_id": removed.id,
            "state": removed.state,
            "queue": queue_list(&queue.queue),
        }))
    }
}

fn queue_list(queue: &[PrintRequest]) -> Vec<Value> {
    queue
        .iter()
        .map(|r| json!({"request_id": r.id, "device_id": r.device_id, "title": r.title}))
        .collect()
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::testkit::*;
    use physical_types::permissions::{AutoPermissions, PermissionMode};

    /// A context in `mode` that also grants `start_print`, as the person's config would for a harness that asks.
    fn with_start(f: &Fixture, mode: PermissionMode) -> ToolContext {
        let mut ctx = f.ctx(mode);
        ctx.permissions = AutoPermissions {
            mode,
            extra: [Capability::StartPrint].into(),
        };
        ctx
    }

    fn start_input(id: &PrintRequestId) -> Value {
        json!({"request_id": id.to_string(), "bed_clear": true, "filament_loaded": true})
    }

    #[tokio::test]
    async fn any_agent_removes_a_queued_print_but_never_a_running_one() {
        let f = Fixture::new();
        let tool = RemoveFromQueue::new(&f.deps());
        let ctx = f.ctx(PermissionMode::Plan);
        for (state, instead) in [
            (PrintRequestState::Running, "cancel_print"),
            (PrintRequestState::Done, "not in the queue"),
        ] {
            let id = f.put_request("dev_one", state);
            let err = tool.call(&ctx, json!({"request_id": id})).await;
            assert!(
                matches!(&err, Err(ToolError::InvalidInput(m)) if m.contains(instead)),
                "{err:?}"
            );
            assert_eq!(f.printing.state_of(&id), Some(state));
        }
        assert!(f.printing.called().is_empty());

        let id = f.put_request("dev_one", PrintRequestState::Queued);
        let out = tool.call(&ctx, json!({"request_id": id})).await.unwrap();
        assert_eq!(out["state"], "cancelled");
        assert_eq!(out["queue"], json!([]));
    }

    #[tokio::test]
    async fn start_refuses_unless_both_things_are_confirmed() {
        let f = Fixture::new();
        let id = f.put_request("dev_one", PrintRequestState::Queued);
        let ctx = with_start(&f, PermissionMode::Plan);
        for bad in [
            json!({"request_id": id.to_string(), "bed_clear": false, "filament_loaded": true}),
            json!({"request_id": id.to_string(), "bed_clear": true, "filament_loaded": false}),
        ] {
            let err = StartPrint::new(&f.deps())
                .call(&ctx, bad)
                .await
                .unwrap_err();
            assert!(
                matches!(&err, ToolError::InvalidInput(m) if m.contains("bed_clear") && m.contains("filament_loaded")),
                "{err:?}"
            );
        }
        assert!(
            f.printing.called().is_empty(),
            "nothing reached the print service"
        );
    }

    #[tokio::test]
    async fn start_is_refused_without_the_capability_in_every_mode() {
        for mode in [
            PermissionMode::Ask,
            PermissionMode::Design,
            PermissionMode::Plan,
        ] {
            let f = Fixture::new();
            let id = f.put_request("dev_one", PrintRequestState::Queued);
            let err = f
                .registry()
                .invoke(&f.ctx(mode), "start_print", start_input(&id))
                .await
                .unwrap_err();
            assert!(
                matches!(&err, ToolError::Denied(m) if m.contains("`start_print`")),
                "{mode:?}: {err:?}"
            );
            assert!(f.printing.called().is_empty(), "{mode:?}");
        }
    }

    #[tokio::test]
    async fn start_starts_exactly_that_request() {
        let f = Fixture::new();
        let first = f.put_request("dev_one", PrintRequestState::Queued);
        let second = f.put_request("dev_one", PrintRequestState::Queued);
        f.printing.calls.lock().unwrap().clear();

        let out = StartPrint::new(&f.deps())
            .call(&with_start(&f, PermissionMode::Plan), start_input(&second))
            .await
            .unwrap();

        assert_eq!(out["state"], "running");
        assert_eq!(
            f.printing.called(),
            vec![format!(
                "start_request:{second}:bed=true:filament=true:level=false"
            ),]
        );
        assert_eq!(f.printing.state_of(&first), Some(PrintRequestState::Queued));
    }

    #[tokio::test]
    async fn start_with_a_later_time_schedules_instead_of_starting() {
        let f = Fixture::new();
        let id = f.put_request("dev_one", PrintRequestState::Queued);
        let mut input = start_input(&id);
        let later = local_time(Ts(Ts::now().0 + 3_600_000));
        input["not_before"] = json!(later);
        let ctx = with_start(&f, PermissionMode::Plan);
        let out = StartPrint::new(&f.deps()).call(&ctx, input).await.unwrap();
        assert_eq!(out["scheduled_for"], later);
        assert_eq!(out["state"], "queued");
        assert_eq!(
            f.printing.called(),
            vec![format!("schedule_start:{id}:bed=true:filament=true")]
        );

        let out = UnschedulePrint::new(&f.deps())
            .call(
                &f.ctx(PermissionMode::Plan),
                json!({"device_id": "dev_one"}),
            )
            .await
            .unwrap();
        assert_eq!(out["called_off"]["request_id"], json!(id));
    }

    #[tokio::test]
    async fn an_invalid_start_time_never_starts_the_request() {
        let f = Fixture::new();
        let id = f.put_request("dev_one", PrintRequestState::Queued);
        for bad in [
            "7am",
            "2020-01-01T07:00:00+01:00",
            "2999-01-01T07:00:00+01:00",
            "  ",
        ] {
            let mut input = start_input(&id);
            input["not_before"] = json!(bad);
            let err = StartPrint::new(&f.deps())
                .call(&with_start(&f, PermissionMode::Plan), input)
                .await
                .unwrap_err();
            assert!(matches!(err, ToolError::InvalidInput(_)), "{bad}: {err:?}");
            assert_eq!(f.printing.state_of(&id), Some(PrintRequestState::Queued));
        }
        assert!(f.printing.called().is_empty());
    }

    #[tokio::test]
    async fn queue_status_counts_each_printers_line_separately() {
        let f = Fixture::new();
        let a = f.put_request("dev_one", PrintRequestState::Queued);
        let b = f.put_request("dev_two", PrintRequestState::Queued);
        let c = f.put_request("dev_one", PrintRequestState::Queued);
        let ctx = f.ctx(PermissionMode::Plan);
        let snapshot = f
            .registry()
            .invoke(&ctx, "queue_status", json!({}))
            .await
            .unwrap();
        let entries = &snapshot["queue"];
        for (i, (id, position)) in [(a, 1), (b, 1), (c, 2)].into_iter().enumerate() {
            assert_eq!(entries[i]["request_id"], json!(id));
            assert_eq!(entries[i]["position"], position);
        }
    }

    #[tokio::test]
    async fn start_refuses_requests_that_are_not_queued() {
        let f = Fixture::new();
        let declined = f.put_request("dev_one", PrintRequestState::Declined);
        let err = StartPrint::new(&f.deps())
            .call(
                &with_start(&f, PermissionMode::Plan),
                start_input(&declined),
            )
            .await
            .unwrap_err();
        assert!(
            matches!(&err, ToolError::InvalidInput(m) if m.contains("declined") && m.contains("cannot be started")),
            "{err:?}"
        );
        assert!(f.printing.called().is_empty());
    }

    #[tokio::test]
    async fn a_refused_start_says_the_request_is_still_queued() {
        let f = Fixture::new();
        let id = f.put_request("dev_one", PrintRequestState::Queued);
        *f.printing.refuse_with.lock().unwrap() = Some("printer is busy".into());
        let err = StartPrint::new(&f.deps())
            .call(&with_start(&f, PermissionMode::Plan), start_input(&id))
            .await
            .unwrap_err();
        assert!(
            matches!(&err, ToolError::Failed(m) if m.contains("printer is busy") && m.contains("still in the queue")),
            "{err:?}"
        );
        assert_eq!(f.printing.state_of(&id), Some(PrintRequestState::Queued));
    }

    #[tokio::test]
    async fn cancel_print_stops_a_print_and_needs_start_print() {
        let f = Fixture::new();
        let id = f.put_request("dev_one", PrintRequestState::Running);
        let denied = f
            .registry()
            .invoke(
                &f.ctx(PermissionMode::Plan),
                "cancel_print",
                json!({"request_id": id.to_string()}),
            )
            .await;
        assert!(matches!(denied, Err(ToolError::Denied(_))));
        assert!(f.printing.called().is_empty());

        let out = f
            .registry()
            .invoke(
                &with_start(&f, PermissionMode::Plan),
                "cancel_print",
                json!({"request_id": id.to_string()}),
            )
            .await
            .unwrap();
        assert_eq!(out["state"], "cancelled");
        assert_eq!(f.printing.called(), vec!["cancel:Person".to_string()]);
    }

    #[tokio::test]
    async fn cancel_print_passes_on_an_unconfirmed_stop() {
        let f = Fixture::new();
        let id = f.put_request("dev_one", PrintRequestState::Running);
        let warning = "the printer did not confirm the stop; check the printer";
        *f.printing.cancel_reason.lock().unwrap() = Some(warning.into());
        let out = CancelPrint::new(&f.deps())
            .call(
                &with_start(&f, PermissionMode::Plan),
                json!({"request_id": id}),
            )
            .await
            .unwrap();
        assert_eq!(out["state"], "cancelled");
        assert!(out["message"].as_str().unwrap().contains(warning));
    }

    #[tokio::test]
    async fn reorder_queue_puts_the_list_in_order_and_refuses_repeats() {
        let f = Fixture::new();
        let a = f.put_request("dev_one", PrintRequestState::Queued);
        let b = f.put_request("dev_one", PrintRequestState::Queued);
        let tool = ReorderQueue::new(&f.deps());
        let ctx = f.ctx(PermissionMode::Plan);

        let err = tool
            .call(&ctx, json!({"order": [a.to_string(), a.to_string()]}))
            .await
            .unwrap_err();
        assert!(matches!(err, ToolError::InvalidInput(m) if m.contains("twice")));
        assert!(f.printing.called().is_empty());

        let out = tool
            .call(&ctx, json!({"order": [b.to_string(), a.to_string()]}))
            .await
            .unwrap();
        assert_eq!(out["queue"][0]["request_id"], json!(b));
        assert_eq!(f.printing.called(), vec!["reorder".to_string()]);
    }
}
