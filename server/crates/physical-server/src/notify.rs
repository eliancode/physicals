//! Calling the agent back when its print moves in the queue or ends.
//!
//! `file_print_request` and `start_print` register the thread the agent runs in. When the request ends, this sends that
//! thread one message through T3 Code's own CLI (`t3 thread send <thread> <message>`): an idle thread starts a turn with it, a busy
//! thread gets it as its next turn. Nothing is interrupted.
//!
//! When the queue is reordered, each thread whose print changed place is told its new place. The message waits until
//! the order has been left alone for [`QUIET`], so moving things around sends one message, and none if everything is
//! back where it was.
//!
//! The watches live in a small JSON file next to the event log, so a restart of the server (or of T3 Code, which has
//! to be running to take the message) loses nothing: a print that ended in the meantime is found on the next
//! pass, and a message that could not be delivered is retried every [`TICK`] for a day.

use async_trait::async_trait;
use physical_printing::PrintService;
use physical_store::EventStore;
use physical_tools::{AFTER_PRINT_PHOTO, PrintCallbacks, PrintLog};
use physical_types::event::Event;
use physical_types::printing::{PrintRequest, PrintRequestState};
use physical_types::{PrintRequestId, StreamId};
use serde::{Deserialize, Serialize};
use std::collections::BTreeMap;
use std::path::PathBuf;
use std::sync::{Arc, Mutex};
use std::time::Duration;
use tokio::sync::broadcast::error::RecvError;
use tracing::{info, warn};

/// How often undelivered messages are retried and unseen endings are looked for.
const TICK: Duration = Duration::from_secs(30);
/// Delivery attempts before a message is given up on (one day of ticks).
const MAX_ATTEMPTS: u32 = 2880;
/// How long one `t3 thread send` may take. The CLI starts the desktop app's bundled runtime each time.
const SEND_TIMEOUT: Duration = Duration::from_secs(90);
/// How long the queue must be left alone before moved prints are reported.
const QUIET: Duration = Duration::from_secs(30);

/// How a message reaches a thread. A trait so the tests do not need T3 Code.
#[async_trait]
pub trait ThreadSender: Send + Sync {
    async fn send(&self, thread_id: &str, message: &str) -> Result<(), String>;
}

/// `t3 thread send <thread> <message>`, with the CLI the T3 Code desktop app writes (`~/.t3/bin/t3`).
pub struct T3Cli {
    pub path: PathBuf,
}

#[async_trait]
impl ThreadSender for T3Cli {
    async fn send(&self, thread_id: &str, message: &str) -> Result<(), String> {
        let run = tokio::process::Command::new(&self.path)
            .args(["thread", "send", thread_id, message])
            .stdin(std::process::Stdio::null())
            .kill_on_drop(true)
            .output();
        let out = tokio::time::timeout(SEND_TIMEOUT, run)
            .await
            .map_err(|_| format!("`t3 thread send` took longer than {SEND_TIMEOUT:?}"))?
            .map_err(|e| format!("could not run {}: {e}", self.path.display()))?;
        if out.status.success() {
            return Ok(());
        }
        let err = String::from_utf8_lossy(&out.stderr);
        let stdout = String::from_utf8_lossy(&out.stdout);
        let text = if err.trim().is_empty() { stdout } else { err };
        Err(format!(
            "`t3 thread send` failed with {}: {}",
            out.status,
            text.trim().chars().take(300).collect::<String>()
        ))
    }
}

#[derive(Clone, Debug, Default, Serialize, Deserialize, PartialEq)]
struct Watch {
    thread_id: String,
    /// Set once the print has ended; from then on the message is only waiting to be delivered.
    #[serde(default)]
    message: Option<String>,
    #[serde(default)]
    attempts: u32,
    /// Set while a reorder is unreported: the place on its printer (1 = next) the thread last knew.
    #[serde(default)]
    known_place: Option<usize>,
    /// Set while the thread has not been told that a confirmed start did not happen: why.
    #[serde(default)]
    not_started: Option<String>,
}

/// What the message needs to ask for a print summary: the model the person chose and where the records are.
#[derive(Clone)]
pub struct SummaryNote {
    pub model: String,
    pub folder: PathBuf,
}

pub struct Notifier {
    path: PathBuf,
    cli_path: Option<PathBuf>,
    sender: Arc<dyn ThreadSender>,
    printing: Arc<dyn PrintService>,
    /// Where the photos of a print are. `Some` only when the person lets agents see them.
    photos: Option<Arc<PrintLog>>,
    /// `Some` only when the person turned on summaries by an agent's cheapest model.
    summaries: Option<SummaryNote>,
    watches: Mutex<BTreeMap<String, Watch>>,
}

impl Notifier {
    /// Load the watches left in `path` by an earlier run. `cli_path` is only used to refuse a callback early when
    /// T3's CLI is missing (`None` skips that check, as in tests).
    pub fn open(
        path: PathBuf,
        cli_path: Option<PathBuf>,
        sender: Arc<dyn ThreadSender>,
        printing: Arc<dyn PrintService>,
        photos: Option<Arc<PrintLog>>,
        summaries: Option<SummaryNote>,
    ) -> Arc<Self> {
        let watches = std::fs::read(&path)
            .ok()
            .and_then(|b| serde_json::from_slice(&b).ok())
            .unwrap_or_default();
        Arc::new(Self {
            path,
            cli_path,
            sender,
            printing,
            photos,
            summaries,
            watches: Mutex::new(watches),
        })
    }

    fn lock(&self) -> std::sync::MutexGuard<'_, BTreeMap<String, Watch>> {
        self.watches.lock().unwrap_or_else(|e| e.into_inner())
    }

    fn save(&self, watches: &BTreeMap<String, Watch>) {
        let write = || -> std::io::Result<()> {
            let tmp = self.path.with_extension("json.tmp");
            std::fs::write(&tmp, serde_json::to_vec_pretty(watches)?)?;
            std::fs::rename(&tmp, &self.path)
        };
        if let Err(e) = write() {
            warn!(path = %self.path.display(), "saving print callbacks failed: {e}");
        }
    }

    /// Run until the process exits: listen to the event feed, and every [`TICK`] look again.
    pub fn spawn(self: &Arc<Self>, events: Arc<dyn EventStore>) {
        let me = self.clone();
        let mut rx = events.subscribe();
        tokio::spawn(async move {
            me.pass(None).await;
            let mut tick = tokio::time::interval(TICK);
            tick.tick().await;
            // Set while a reorder is settling; every further one pushes it back.
            let mut quiet: Option<tokio::time::Instant> = None;
            loop {
                tokio::select! {
                    msg = rx.recv() => match msg {
                        Ok(row) => {
                            if let Event::PrintQueueReordered { previous, .. } = &row.event {
                                me.moved(previous).await;
                                quiet = Some(tokio::time::Instant::now() + QUIET);
                            }
                            if let Event::PrintRequestMoved {
                                request_id,
                                to,
                                reason,
                                ..
                            } = row.event
                                && matches!(row.stream, StreamId::PrintRequest(_))
                            {
                                if to.is_terminal() {
                                    me.pass(Some((request_id, to, reason))).await;
                                } else if to == PrintRequestState::Queued
                                    && let Some(why) = reason
                                {
                                    me.start_did_not_happen(&request_id, why).await;
                                }
                            }
                        }
                        // Events were missed: look at every watched request.
                        Err(RecvError::Lagged(_)) => me.pass(None).await,
                        Err(RecvError::Closed) => return,
                    },
                    _ = tick.tick() => {
                        me.pass(None).await;
                        // Retries a message about a move that could not be delivered.
                        if quiet.is_none() {
                            me.tell_moves().await;
                        }
                    }
                    _ = tokio::time::sleep_until(quiet.unwrap_or_else(tokio::time::Instant::now)),
                        if quiet.is_some() =>
                    {
                        quiet = None;
                        me.tell_moves().await;
                    }
                }
            }
        });
    }

    /// One look: note the watched requests that ended, then deliver what is waiting. `ended` is the ending the
    /// event feed just reported.
    async fn pass(&self, ended: Option<(PrintRequestId, PrintRequestState, Option<String>)>) {
        let open: Vec<String> = self
            .lock()
            .iter()
            .filter(|(_, w)| w.message.is_none())
            .map(|(id, _)| id.clone())
            .collect();
        for id in open {
            match self.printing.get(&PrintRequestId::from(id.as_str())).await {
                Ok(mut req) => {
                    // The event log broadcasts before the print manager finishes applying the row,
                    // so overlay the terminal move we just heard if the projection has not caught up yet.
                    if let Some((ended_id, to, reason)) = &ended
                        && ended_id.as_str() == id
                        && !req.state.is_terminal()
                    {
                        req.state = *to;
                        if *to != PrintRequestState::Done {
                            req.reason = reason.clone();
                        }
                    }
                    if req.state.is_terminal() {
                        let mut message = ended_message(&req);
                        if let Some(note) = &self.summaries
                            && matches!(
                                req.state,
                                PrintRequestState::Done | PrintRequestState::Failed
                            )
                        {
                            message += &summary_note(note, &id);
                        }
                        if let Some(log) = &self.photos
                            && let Some(dir) = log.photos_dir(&id).await
                        {
                            message += &photos_note(&dir);
                        }
                        let mut w = self.lock();
                        if let Some(watch) = w.get_mut(&id) {
                            watch.message = Some(message);
                        }
                        self.save(&w);
                    }
                }
                Err(physical_printing::PrintError::NotFound(_)) => {
                    let mut w = self.lock();
                    w.remove(&id);
                    self.save(&w);
                }
                Err(e) => warn!(request = %id, "reading a watched print request failed: {e}"),
            }
        }
        self.deliver().await;
        self.tell_not_started().await;
    }

    /// The print is back in the queue, so its thread keeps being watched for the real end.
    async fn start_did_not_happen(&self, id: &PrintRequestId, why: String) {
        {
            let mut w = self.lock();
            let Some(watch) = w.get_mut(id.as_str()) else {
                return;
            };
            watch.not_started = Some(why);
            self.save(&w);
        }
        self.tell_not_started().await;
    }

    /// A send that fails stays pending, until the print ends and its ending is the news.
    async fn tell_not_started(&self) {
        let pending: Vec<(String, Watch)> = self
            .lock()
            .iter()
            .filter(|(_, w)| w.not_started.is_some() && w.message.is_none())
            .map(|(id, w)| (id.clone(), w.clone()))
            .collect();
        for (id, watch) in pending {
            let why = watch.not_started.unwrap_or_default();
            let text = format!(
                "[Automatic message from the physical server, not from the person] The print request {id} was \
                 confirmed but did NOT start: {why}. Nothing is printing. It is first in the queue again, and starts \
                 once the person confirms the bed is clear again. Tell them why, and do not file it again."
            );
            if let Err(e) = self.sender.send(&watch.thread_id, &text).await {
                warn!(request = %id, "telling the agent about a start that did not happen failed, will retry: {e}");
                continue;
            }
            info!(request = %id, "told the agent its print did not start");
            let mut w = self.lock();
            if let Some(watch) = w.get_mut(&id) {
                watch.not_started = None;
            }
            self.save(&w);
        }
    }

    /// The queue was reordered: remember where each watched print was, unless an earlier move is still unreported.
    async fn moved(&self, previous: &[PrintRequestId]) {
        let mut on_device = BTreeMap::new();
        for id in previous {
            let Ok(req) = self.printing.get(id).await else {
                continue;
            };
            let place: &mut usize = on_device.entry(req.device_id).or_default();
            *place += 1;
            if let Some(watch) = self.lock().get_mut(id.as_str()) {
                watch.known_place.get_or_insert(*place);
            }
        }
        self.save(&self.lock());
    }

    /// Tell each thread about its prints that are no longer where it last knew them. A send that fails stays pending.
    async fn tell_moves(&self) {
        let pending: Vec<(String, Watch)> = self
            .lock()
            .iter()
            .filter(|(_, w)| w.known_place.is_some() && w.message.is_none())
            .map(|(id, w)| (id.clone(), w.clone()))
            .collect();
        if pending.is_empty() {
            return;
        }
        let queue = match self.printing.queue().await {
            Ok(view) => view.queue,
            Err(e) => return warn!("reading the queue failed: {e}"),
        };
        let mut threads: BTreeMap<String, Vec<(String, Option<Move>)>> = BTreeMap::new();
        for (id, watch) in pending {
            let moved = queue.iter().find(|r| r.id.as_str() == id).and_then(|req| {
                let now = queue
                    .iter()
                    .filter(|r| r.device_id == req.device_id)
                    .position(|r| r.id == req.id)?
                    + 1;
                let was = watch.known_place?;
                (was != now).then(|| Move {
                    req: req.clone(),
                    was,
                    now,
                })
            });
            threads
                .entry(watch.thread_id)
                .or_default()
                .push((id, moved));
        }
        for (thread, prints) in threads {
            let moves: Vec<&Move> = prints.iter().filter_map(|(_, m)| m.as_ref()).collect();
            if !moves.is_empty() {
                if let Err(e) = self
                    .sender
                    .send(&thread, &moved_message(&moves, &queue))
                    .await
                {
                    warn!(thread = %thread, "telling the agent about the new order failed, will retry: {e}");
                    continue;
                }
                info!(thread = %thread, "told the agent the queue was reordered");
            }
            let mut w = self.lock();
            for (id, _) in &prints {
                if let Some(watch) = w.get_mut(id) {
                    watch.known_place = None;
                }
            }
            self.save(&w);
        }
    }

    async fn deliver(&self) {
        let due: Vec<(String, Watch)> = self
            .lock()
            .iter()
            .filter(|(_, w)| w.message.is_some())
            .map(|(id, w)| (id.clone(), w.clone()))
            .collect();
        for (id, watch) in due {
            let message = watch.message.clone().unwrap_or_default();
            match self.sender.send(&watch.thread_id, &message).await {
                Ok(()) => {
                    info!(request = %id, thread = %watch.thread_id, "told the agent its print ended");
                    let mut w = self.lock();
                    w.remove(&id);
                    self.save(&w);
                }
                Err(e) => {
                    let mut w = self.lock();
                    if let Some(entry) = w.get_mut(&id) {
                        entry.attempts += 1;
                        if entry.attempts >= MAX_ATTEMPTS {
                            warn!(request = %id, "giving up telling the agent: {e}");
                            w.remove(&id);
                        } else {
                            warn!(request = %id, attempt = entry.attempts, "telling the agent failed, will retry: {e}");
                        }
                    }
                    self.save(&w);
                }
            }
        }
    }

    #[cfg(test)]
    fn snapshot(&self) -> BTreeMap<String, Watch> {
        self.lock().clone()
    }
}

impl PrintCallbacks for Notifier {
    fn register(&self, request_id: &PrintRequestId, thread_id: &str) -> Result<(), String> {
        if let Some(cli) = &self.cli_path
            && !cli.exists()
        {
            return Err(format!(
                "T3 Code's command line ({}) is not there, so the server cannot message a thread",
                cli.display()
            ));
        }
        let mut w = self.lock();
        w.insert(
            request_id.as_str().to_string(),
            Watch {
                thread_id: thread_id.to_string(),
                ..Watch::default()
            },
        );
        self.save(&w);
        Ok(())
    }

    fn forget(&self, request_id: &PrintRequestId, thread_id: Option<&str>) -> Option<String> {
        let mut w = self.lock();
        let watch = w.get(request_id.as_str())?;
        if thread_id.is_some_and(|t| t != watch.thread_id) {
            return None;
        }
        let watch = w.remove(request_id.as_str())?;
        self.save(&w);
        Some(watch.thread_id)
    }

    fn order_seen(&self, thread_id: &str, places: &[(PrintRequestId, usize)]) {
        let mut w = self.lock();
        for (id, place) in places {
            if let Some(watch) = w.get_mut(id.as_str())
                && watch.thread_id == thread_id
            {
                watch.known_place = Some(*place);
            }
        }
        self.save(&w);
    }
}

struct Move {
    req: PrintRequest,
    was: usize,
    now: usize,
}

fn nth(n: usize) -> String {
    let suffix = match (n % 10, n % 100) {
        (1, r) if r != 11 => "st",
        (2, r) if r != 12 => "nd",
        (3, r) if r != 13 => "rd",
        _ => "th",
    };
    format!("{n}{suffix}")
}

/// What the agent reads after a reorder: its prints' new places and the queue of each printer they are on.
fn moved_message(moves: &[&Move], queue: &[PrintRequest]) -> String {
    let mut text =
        "[Automatic message from the physical server, not from the person] The print queue was reordered."
            .to_string();
    for m in moves {
        text += &format!(
            " \"{}\" (request {}) is now {} in line on printer {}, was {}.",
            m.req.title,
            m.req.id,
            nth(m.now),
            m.req.device_id,
            nth(m.was)
        );
    }
    let devices: std::collections::BTreeSet<_> = moves.iter().map(|m| &m.req.device_id).collect();
    for device in devices {
        let line: Vec<String> = queue
            .iter()
            .filter(|r| &r.device_id == device)
            .enumerate()
            .map(|(i, r)| format!("{}. \"{}\"", i + 1, r.title))
            .collect();
        text += &format!(" Queue on {device} now: {}.", line.join(", "));
    }
    text + " Do not change the order back. Update your plan and the part's log where they depend on it."
}

/// What the agent reads. It says plainly that it is automatic and what the server can and cannot know.
fn ended_message(req: &PrintRequest) -> String {
    let what = format!(
        "\"{}\" (request {}, printer {})",
        req.title, req.id, req.device_id
    );
    let body = match req.state {
        PrintRequestState::Done => format!(
            "The print {what} finished. The server deducts the estimated {:.0} g of filament if a loaded \
             spool was recorded. The server cannot see the part: ask the person whether it came out \
             as expected.",
            req.summary.weight_g
        ),
        PrintRequestState::Failed => format!(
            "The print {what} FAILED: {}",
            req.reason.as_deref().unwrap_or("no reason was recorded")
        ),
        PrintRequestState::Cancelled => match &req.reason {
            Some(reason) => format!("The request for {what} was cancelled: {reason}."),
            None => format!("The request for {what} was cancelled before it ran."),
        },
        other => format!("The print {what} ended as {other:?}."),
    };
    format!(
        "[Automatic message from the physical server, not from the person] {body} Tell the person, and record \
         the outcome in the part's log and with `record_observation`."
    )
}

/// Asks for the print's summary, only when the person turned summaries on. The briefing says how, and when to ask the
/// person to measure; this only points at it, so the message stays short.
fn summary_note(note: &SummaryNote, request_id: &str) -> String {
    format!(
        " The person has print summaries on: once they have said how the part came out, have a sub-agent on `{}` write \
         it, as `physical_briefing` says. The print's record is `print.md` in the folder ending in `_{request_id}` \
         inside {}.",
        note.model,
        note.folder.display()
    )
}

/// Offers the photos of the print that ended. The agent opens them only if it wants to: every one costs tokens.
fn photos_note(dir: &std::path::Path) -> String {
    format!(
        " The person lets you see the camera's photos of this print, if you need them: {}. They are named by time; \
         `{AFTER_PRINT_PHOTO}` is the one after the print and can take a few seconds to appear. Open only the few \
         that help. They show the person's printer and room: do not copy them into a project, git, a pull request or \
         an upload unless the person asks. A photo does not tell you that the bed is clear or the part is good: the \
         person judges that.",
        dir.display()
    )
}

#[cfg(test)]
mod tests {
    use super::*;
    use physical_api::fakes::FakePrinting;
    use physical_types::event::Actor;
    use physical_types::{BlobRef, DeviceId};

    #[derive(Default)]
    struct Recorder {
        sent: Mutex<Vec<(String, String)>>,
        fail: Mutex<bool>,
    }
    #[async_trait]
    impl ThreadSender for Recorder {
        async fn send(&self, thread_id: &str, message: &str) -> Result<(), String> {
            if *self.fail.lock().unwrap() {
                return Err("T3 Code is not running".into());
            }
            self.sent
                .lock()
                .unwrap()
                .push((thread_id.into(), message.into()));
            Ok(())
        }
    }

    fn setup() -> (
        Arc<Notifier>,
        Arc<Recorder>,
        Arc<FakePrinting>,
        tempfile::TempDir,
    ) {
        let dir = tempfile::tempdir().unwrap();
        let rec = Arc::new(Recorder::default());
        let printing = Arc::new(FakePrinting::default());
        let n = Notifier::open(
            dir.path().join("cb.json"),
            None,
            rec.clone(),
            printing.clone(),
            None,
            None,
        );
        (n, rec, printing, dir)
    }

    fn running(printing: &FakePrinting) -> PrintRequestId {
        let blob = BlobRef {
            sha256: "a".repeat(64),
            size: 1,
            name: None,
            media_type: None,
        };
        printing
            .seed_request(&DeviceId::from("cc2"), "Bracket", blob)
            .id
    }

    #[tokio::test]
    async fn a_request_still_running_sends_nothing() {
        let (n, rec, printing, _d) = setup();
        let id = running(&printing);
        n.register(&id, "thread-1").unwrap();
        n.pass(None).await;
        assert!(rec.sent.lock().unwrap().is_empty());
        assert_eq!(n.snapshot().len(), 1);
    }

    #[tokio::test]
    async fn an_ended_print_sends_one_message_and_the_watch_goes() {
        let (n, rec, printing, _d) = setup();
        let id = running(&printing);
        n.register(&id, "thread-1").unwrap();
        printing.cancel(&id, Actor::Person).await.unwrap();
        n.pass(Some((id.clone(), PrintRequestState::Cancelled, None)))
            .await;
        n.pass(None).await;
        let sent = rec.sent.lock().unwrap().clone();
        assert_eq!(sent.len(), 1, "{sent:?}");
        assert_eq!(sent[0].0, "thread-1");
        assert!(sent[0].1.contains("Bracket") && sent[0].1.contains("cancelled"));
        assert!(n.snapshot().is_empty());
    }

    #[tokio::test]
    async fn delivers_immediately_even_before_projection_catches_up() {
        let (n, rec, printing, _d) = setup();
        let id = running(&printing);
        n.register(&id, "thread-1").unwrap();
        // Do NOT mutate `printing`: simulate the event broadcast arriving before `State::apply`.
        n.pass(Some((
            id.clone(),
            PrintRequestState::Failed,
            Some("filament runout".into()),
        )))
        .await;
        let sent = rec.sent.lock().unwrap().clone();
        assert_eq!(sent.len(), 1, "{sent:?}");
        assert!(sent[0].1.contains("FAILED") && sent[0].1.contains("filament runout"));
        assert!(n.snapshot().is_empty());
    }

    #[tokio::test]
    async fn a_start_that_did_not_happen_is_told_once_and_the_print_stays_watched() {
        let (n, rec, printing, _d) = setup();
        let id = running(&printing);
        n.register(&id, "thread-1").unwrap();
        *rec.fail.lock().unwrap() = true;
        n.start_did_not_happen(&id, "connection reset".into()).await;
        *rec.fail.lock().unwrap() = false;
        n.pass(None).await;
        n.pass(None).await;
        let sent = rec.sent.lock().unwrap().clone();
        assert_eq!(sent.len(), 1, "{sent:?}");
        assert!(sent[0].1.contains("did NOT start: connection reset"));
        assert_eq!(n.snapshot().len(), 1, "still watched until it ends");
    }

    #[tokio::test]
    async fn only_the_thread_that_removed_a_print_itself_is_not_told() {
        let (n, rec, printing, _d) = setup();
        for (remover, told) in [("thread-1", 0), ("thread-2", 1)] {
            let id = running(&printing);
            n.register(&id, "thread-1").unwrap();
            n.forget(&id, Some(remover));
            printing.remove_from_queue(&id, Actor::Agent).await.unwrap();
            n.pass(Some((id, PrintRequestState::Cancelled, None))).await;
            assert_eq!(rec.sent.lock().unwrap().len(), told, "{remover}");
            assert!(n.snapshot().is_empty());
        }
    }

    #[tokio::test]
    async fn an_undelivered_message_is_kept_and_retried_also_after_a_restart() {
        let (n, rec, printing, dir) = setup();
        let id = running(&printing);
        n.register(&id, "thread-1").unwrap();
        printing.cancel(&id, Actor::Person).await.unwrap();
        *rec.fail.lock().unwrap() = true;
        n.pass(None).await;
        assert!(rec.sent.lock().unwrap().is_empty());
        let kept = n.snapshot();
        assert_eq!(kept[id.as_str()].attempts, 1);

        // A new server process reads the file and delivers once T3 Code is back.
        *rec.fail.lock().unwrap() = false;
        let again = Notifier::open(
            dir.path().join("cb.json"),
            None,
            rec.clone(),
            printing,
            None,
            None,
        );
        again.pass(None).await;
        assert_eq!(rec.sent.lock().unwrap().len(), 1);
        assert!(again.snapshot().is_empty());
    }

    /// Two queued prints of two threads, then swapped.
    async fn swapped(n: &Notifier, printing: &FakePrinting) -> (PrintRequestId, PrintRequestId) {
        let a = running(printing);
        let b = running(printing);
        n.register(&a, "thread-a").unwrap();
        n.register(&b, "thread-b").unwrap();
        printing.reorder(vec![b.clone(), a.clone()]).await.unwrap();
        n.moved(&[a.clone(), b.clone()]).await;
        (a, b)
    }

    #[tokio::test]
    async fn a_reorder_tells_every_thread_whose_print_moved_once() {
        let (n, rec, printing, _d) = setup();
        swapped(&n, &printing).await;
        *rec.fail.lock().unwrap() = true;
        n.tell_moves().await;
        *rec.fail.lock().unwrap() = false;
        n.tell_moves().await;
        n.tell_moves().await;
        let sent = rec.sent.lock().unwrap().clone();
        assert_eq!(sent.len(), 2, "{sent:?}");
        assert_eq!(sent[0].0, "thread-a");
        assert!(
            sent[0].1.contains("now 2nd in line") && sent[0].1.contains("was 1st"),
            "{sent:?}"
        );
        assert_eq!(n.snapshot().len(), 2, "still watched until they end");
    }

    #[tokio::test]
    async fn moving_it_back_before_the_message_sends_nothing() {
        let (n, rec, printing, _d) = setup();
        let (a, b) = swapped(&n, &printing).await;
        printing.reorder(vec![a.clone(), b.clone()]).await.unwrap();
        n.moved(&[b, a]).await;
        n.tell_moves().await;
        assert!(rec.sent.lock().unwrap().is_empty());
        assert!(n.snapshot().values().all(|w| w.known_place.is_none()));
    }

    #[tokio::test]
    async fn the_thread_that_reordered_is_not_told() {
        let (n, rec, printing, _d) = setup();
        let (a, b) = swapped(&n, &printing).await;
        n.order_seen("thread-a", &[(b, 1), (a, 2)]);
        n.tell_moves().await;
        let sent = rec.sent.lock().unwrap().clone();
        assert_eq!(sent.len(), 1, "{sent:?}");
        assert_eq!(sent[0].0, "thread-b");
    }

    #[test]
    fn registering_is_refused_when_the_t3_cli_is_missing() {
        let dir = tempfile::tempdir().unwrap();
        let n = Notifier::open(
            dir.path().join("cb.json"),
            Some(dir.path().join("no-such-t3")),
            Arc::new(Recorder::default()),
            Arc::new(FakePrinting::default()),
            None,
            None,
        );
        let err = n.register(&PrintRequestId::new(), "thread-1").unwrap_err();
        assert!(err.contains("not there"), "{err}");
    }

    /// The photos' folder is named to the agent only when the person allows it, and only if there is one.
    #[tokio::test]
    async fn the_photos_are_offered_only_when_the_person_lets_agents_see_them() {
        for (allowed, photographed) in [(true, true), (true, false), (false, true)] {
            let dir = tempfile::tempdir().unwrap();
            let rec = Arc::new(Recorder::default());
            let printing = Arc::new(FakePrinting::default());
            let log = Arc::new(
                PrintLog::new(dir.path().join("log.jsonl")).with_folder(dir.path().join("prints")),
            );
            let n = Notifier::open(
                dir.path().join("cb.json"),
                None,
                rec.clone(),
                printing.clone(),
                allowed.then(|| log.clone()),
                None,
            );
            let id = running(&printing);
            n.register(&id, "thread-1").unwrap();
            if photographed {
                let req = printing.get(&id).await.unwrap();
                log.save_after_print_photo(&req, b"jpeg").await.unwrap();
            }
            n.pass(Some((id, PrintRequestState::Done, None))).await;
            let sent = rec.sent.lock().unwrap().clone();
            assert_eq!(sent.len(), 1);
            let told = sent[0].1.contains("photo") || sent[0].1.contains("prints");
            assert_eq!(told, allowed && photographed, "{}", sent[0].1);
        }
    }

    /// The summary is asked for only when the person turned it on, and only for a print that really ran.
    #[tokio::test]
    async fn a_summary_is_asked_for_only_when_on_and_only_after_a_print_ran() {
        let note = || SummaryNote {
            model: "haiku".into(),
            folder: "/srv/prints".into(),
        };
        for (on, end, asked) in [
            (true, PrintRequestState::Done, true),
            (true, PrintRequestState::Failed, true),
            (true, PrintRequestState::Cancelled, false),
            (false, PrintRequestState::Done, false),
            (false, PrintRequestState::Failed, false),
        ] {
            let dir = tempfile::tempdir().unwrap();
            let rec = Arc::new(Recorder::default());
            let printing = Arc::new(FakePrinting::default());
            let n = Notifier::open(
                dir.path().join("cb.json"),
                None,
                rec.clone(),
                printing.clone(),
                None,
                on.then(note),
            );
            let id = running(&printing);
            n.register(&id, "thread-1").unwrap();
            n.pass(Some((id.clone(), end, None))).await;
            let sent = rec.sent.lock().unwrap().clone();
            assert_eq!(sent.len(), 1);
            let text = &sent[0].1;
            assert_eq!(
                text.contains("print summaries on"),
                asked,
                "{on} {end:?}: {text}"
            );
            if asked {
                assert!(
                    text.contains("`haiku`") && text.contains(&format!("_{id}")),
                    "{text}"
                );
                assert!(
                    !text.to_lowercase().contains("measure"),
                    "measuring is the briefing's rule, not every message's"
                );
            }
        }
    }
}
