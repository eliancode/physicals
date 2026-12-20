//! Desktop notifications for the print queue.
//!
//! When a print ends and something else is queued for that printer, the person gets a notification with one button:
//! "Bed clear, print now". Pressing it is their statement that the bed is clear and the filament is loaded, and
//! starts exactly the print the notification names. It is void if the printer has been used since. A scheduled
//! start that is dropped is reported the same way, without a button.
//!
//! Only a press of the button counts: a click on the notification itself or closing it does nothing.

use async_trait::async_trait;
use physical_printing::PrintService;
use physical_store::EventStore;
use physical_tools::UNSCHEDULED_BY_PERSON;
use physical_types::PrintRequestId;
use physical_types::event::Event;
use physical_types::printing::{PrintRequest, PrintRequestState};
use std::path::PathBuf;
use std::sync::Arc;
use tokio::sync::broadcast::error::RecvError;
use tracing::{info, warn};

/// The id of the button. Not `default`, which a click on the notification's body would send.
const ACTION: &str = "start";
const BUTTON: &str = "Bed clear, print now";

/// Where notifications go. A trait so the tests need no desktop.
#[async_trait]
pub trait Desktop: Send + Sync {
    /// Show a notification. With `button`, wait until it is answered or closed; `true` means it was pressed.
    async fn show(&self, summary: &str, body: &str, button: Option<&str>) -> Result<bool, String>;
}

/// `notify-send` (libnotify).
pub struct NotifySend {
    pub path: PathBuf,
}

#[async_trait]
impl Desktop for NotifySend {
    async fn show(&self, summary: &str, body: &str, button: Option<&str>) -> Result<bool, String> {
        let mut cmd = tokio::process::Command::new(&self.path);
        cmd.args(["--app-name=Physical tools", "--icon=printer"]);
        if let Some(label) = button {
            // Critical stays on screen until the person has seen it.
            cmd.args(["--urgency=critical", "--wait"])
                .arg(format!("--action={ACTION}={label}"));
        }
        let out = cmd
            .arg("--")
            .args([summary, body])
            .stdin(std::process::Stdio::null())
            .kill_on_drop(true)
            .output()
            .await
            .map_err(|e| format!("could not run {}: {e}", self.path.display()))?;
        if !out.status.success() {
            return Err(format!(
                "notify-send failed with {}: {}",
                out.status,
                String::from_utf8_lossy(&out.stderr).trim()
            ));
        }
        Ok(String::from_utf8_lossy(&out.stdout).trim() == ACTION)
    }
}

/// Notification bodies may be read as markup, and titles come from agents.
fn plain(s: &str) -> String {
    s.replace('&', "&amp;")
        .replace('<', "&lt;")
        .replace('>', "&gt;")
}

pub struct BedPrompts {
    desktop: Arc<dyn Desktop>,
    printing: Arc<dyn PrintService>,
}

impl BedPrompts {
    pub fn new(desktop: Arc<dyn Desktop>, printing: Arc<dyn PrintService>) -> Arc<Self> {
        Arc::new(Self { desktop, printing })
    }

    /// Run until the process exits.
    pub fn spawn(self: &Arc<Self>, events: Arc<dyn EventStore>) {
        let me = self.clone();
        let mut rx = events.subscribe();
        tokio::spawn(async move {
            loop {
                match rx.recv().await {
                    Ok(row) => me.on_event(row.event),
                    Err(RecvError::Lagged(n)) => {
                        warn!("missed {n} events; no notification for them")
                    }
                    Err(RecvError::Closed) => return,
                }
            }
        });
    }

    fn on_event(self: &Arc<Self>, event: Event) {
        let me = self.clone();
        match event {
            Event::PrintRequestMoved {
                request_id,
                to,
                reason,
                ..
            } => {
                use PrintRequestState::*;
                if to == Queued
                    && let Some(why) = reason
                {
                    tokio::spawn(async move { me.not_started(&request_id, &why).await });
                    return;
                }
                // A cancel with a reason stopped a running print; without one it only left the queue.
                if matches!(to, Done | Failed) || (to == Cancelled && reason.is_some()) {
                    tokio::spawn(async move { me.print_ended(&request_id, to, reason).await });
                }
            }
            Event::PrintStartUnscheduled {
                request_id, reason, ..
            } if reason != UNSCHEDULED_BY_PERSON => {
                tokio::spawn(async move { me.start_dropped(&request_id, &reason).await });
            }
            _ => {}
        }
    }

    async fn tell(&self, summary: &str, body: &str) {
        if let Err(e) = self.desktop.show(summary, &plain(body), None).await {
            warn!("desktop notification failed: {e}");
        }
    }

    /// A start the person confirmed did not happen. They may have walked away from the printer.
    async fn not_started(&self, id: &PrintRequestId, why: &str) {
        let title = match self.printing.get(id).await {
            Ok(r) => r.title,
            Err(_) => id.to_string(),
        };
        self.tell(
            "Print not started",
            &format!("{title} is back in the queue. Start it again when the bed is clear.\n{why}"),
        )
        .await;
    }

    async fn start_dropped(&self, id: &PrintRequestId, why: &str) {
        let title = match self.printing.get(id).await {
            Ok(r) => r.title,
            Err(_) => id.to_string(),
        };
        self.tell(
            "Scheduled start missed",
            &format!("{title} is still queued.\n{why}"),
        )
        .await;
    }

    /// Ask whether the next print may start. `to` comes from the event: the log is written, and heard, a moment
    /// before the print manager shows the new state.
    async fn print_ended(&self, id: &PrintRequestId, to: PrintRequestState, why: Option<String>) {
        let Some((ended, next)) = self.next_after(id).await else {
            // Nothing to start, but a failure is news: it may have been a start nobody was watching.
            if to == PrintRequestState::Failed
                && let Ok(r) = self.printing.get(id).await
            {
                self.tell(&format!("Failed: {}", r.title), &why.unwrap_or_default())
                    .await;
            }
            return;
        };
        let device = ended.device_id.clone();
        let uses = self.printing.bed_uses(&device);
        let how = match to {
            PrintRequestState::Done => "Finished",
            PrintRequestState::Failed => "Failed",
            _ => "Stopped",
        };
        let body = format!(
            "Next on {device}: {} ({} min)\nClear the bed and check that {} is loaded.",
            next.title,
            next.summary.time_s.div_ceil(60),
            next.summary.material
        ) + if next.time_lapse {
            "\nThe printer's camera records a time-lapse."
        } else {
            ""
        };
        let pressed = self
            .desktop
            .show(
                &format!("{how}: {}", ended.title),
                &plain(&body),
                Some(BUTTON),
            )
            .await;
        match pressed {
            Ok(false) => {}
            Err(e) => warn!("desktop notification failed: {e}"),
            Ok(true) if self.printing.bed_uses(&device) != uses => {
                self.tell(
                    "Not started",
                    "The printer has been used since that notification, so check the bed and start again.",
                )
                .await;
            }
            Ok(true) => match self
                .printing
                .start_request(&next.id, true, true, false)
                .await
            {
                Ok(r) => info!(request = %r.id, "started from the desktop notification"),
                // A start that went back to the queue is told by its event.
                Err(e) if !matches!(e, physical_printing::PrintError::Refused(_)) => {
                    warn!(request = %next.id, "not started from the notification: {e}");
                }
                Err(e) => {
                    self.tell("Not started", &format!("{}: {e}", next.title))
                        .await
                }
            },
        }
    }

    /// The ended request and what is next on its printer, unless nothing is queued or a start is already
    /// scheduled there.
    async fn next_after(&self, ended: &PrintRequestId) -> Option<(PrintRequest, PrintRequest)> {
        let ended = self.printing.get(ended).await.ok()?;
        let view = self.printing.queue().await.ok()?;
        if view
            .scheduled
            .iter()
            .any(|s| s.device_id == ended.device_id)
        {
            return None;
        }
        let next = view
            .queue
            .into_iter()
            .find(|r| r.device_id == ended.device_id)?;
        Some((ended, next))
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use physical_api::fakes::FakePrinting;
    use physical_types::event::Actor;
    use physical_types::{BlobRef, DeviceId};
    use std::sync::Mutex;

    #[derive(Default)]
    struct Recorder {
        shown: Mutex<Vec<(String, String, bool)>>,
        press: Mutex<bool>,
    }

    #[async_trait]
    impl Desktop for Recorder {
        async fn show(
            &self,
            summary: &str,
            body: &str,
            button: Option<&str>,
        ) -> Result<bool, String> {
            self.shown
                .lock()
                .unwrap()
                .push((summary.into(), body.into(), button.is_some()));
            Ok(button.is_some() && *self.press.lock().unwrap())
        }
    }

    fn request(printing: &FakePrinting, title: &str) -> PrintRequestId {
        let blob = BlobRef {
            sha256: "a".repeat(64),
            size: 1,
            name: None,
            media_type: None,
        };
        printing
            .seed_request(&DeviceId::from("cc2"), title, blob)
            .id
    }

    /// One print that ended, one queued behind it.
    async fn setup() -> (
        Arc<BedPrompts>,
        Arc<Recorder>,
        Arc<FakePrinting>,
        PrintRequestId,
        PrintRequestId,
    ) {
        let printing = Arc::new(FakePrinting::default());
        let desktop = Arc::new(Recorder::default());
        let first = request(&printing, "Egg");
        printing
            .start_request(&first, true, true, false)
            .await
            .unwrap();
        let next = request(&printing, "Pencil <1>");
        printing.cancel(&first, Actor::Person).await.unwrap();
        let prompts = BedPrompts::new(desktop.clone(), printing.clone());
        (prompts, desktop, printing, first, next)
    }

    #[tokio::test]
    async fn pressing_the_button_starts_the_print_it_names() {
        let (prompts, desktop, printing, ended, next) = setup().await;
        *desktop.press.lock().unwrap() = true;
        prompts
            .print_ended(&ended, PrintRequestState::Done, None)
            .await;
        let shown = desktop.shown.lock().unwrap().clone();
        assert_eq!(shown[0].0, "Finished: Egg");
        assert!(
            shown[0].1.contains("Next on cc2: Pencil &lt;1&gt;")
                && shown[0].1.contains("Clear the bed")
                && shown[0].2,
            "{shown:?}"
        );
        assert_eq!(
            printing.get(&next).await.unwrap().state,
            PrintRequestState::Running
        );
    }

    #[tokio::test]
    async fn closing_it_starts_nothing() {
        let (prompts, _desktop, printing, ended, next) = setup().await;
        prompts
            .print_ended(&ended, PrintRequestState::Done, None)
            .await;
        assert_eq!(
            printing.get(&next).await.unwrap().state,
            PrintRequestState::Queued
        );
    }

    #[tokio::test]
    async fn an_empty_queue_asks_nothing() {
        let (prompts, desktop, printing, ended, next) = setup().await;
        printing.cancel(&next, Actor::Person).await.unwrap();
        prompts
            .print_ended(&ended, PrintRequestState::Done, None)
            .await;
        assert!(desktop.shown.lock().unwrap().is_empty());
    }

    #[tokio::test]
    async fn a_start_that_did_not_happen_is_told() {
        let (prompts, desktop, _printing, _ended, next) = setup().await;
        prompts.not_started(&next, "no answer").await;
        let shown = desktop.shown.lock().unwrap().clone();
        assert_eq!(shown[0].0, "Print not started");
        assert!(
            shown[0].1.contains("back in the queue") && shown[0].1.contains("no answer"),
            "{shown:?}"
        );
    }

    #[tokio::test]
    async fn a_failure_with_nothing_queued_is_still_told() {
        let (prompts, desktop, printing, ended, next) = setup().await;
        printing.cancel(&next, Actor::Person).await.unwrap();
        prompts
            .print_ended(&ended, PrintRequestState::Failed, Some("clog".into()))
            .await;
        let shown = desktop.shown.lock().unwrap().clone();
        assert_eq!(
            shown,
            [("Failed: Egg".to_string(), "clog".to_string(), false)]
        );
    }
}
