//! Behaviour tests for the print manager, against in-memory doubles of the store and the printers.

use crate::testutil::*;
use crate::{AgentPrintPort, PrintError, PrintService};
use physical_gcode::Check;
use physical_types::device::PrinterState;
use physical_types::event::{Actor, Event};
use physical_types::filament::{PrintReach, PrintUse, Spool, SpoolChange, UseBasis};
use physical_types::printing::PrintRequestState::{self, *};
use physical_types::*;
use std::sync::atomic::Ordering;
use std::time::Duration;

fn refused(r: Result<impl std::fmt::Debug, PrintError>) -> String {
    match r {
        Err(PrintError::Refused(m)) => m,
        other => panic!("expected Refused, got {other:?}"),
    }
}

fn not_found(r: Result<impl std::fmt::Debug, PrintError>) {
    assert!(
        matches!(r, Err(PrintError::NotFound(_))),
        "expected NotFound, got {r:?}"
    );
}

fn moves(store: &MemStore) -> Vec<(PrintRequestState, Actor)> {
    store
        .events()
        .into_iter()
        .filter_map(|e| match e {
            Event::PrintRequestMoved { to, by, .. } => Some((to, by)),
            _ => None,
        })
        .collect()
}

async fn state_of(rig: &Rig, id: &PrintRequestId) -> PrintRequestState {
    rig.mgr.get(id).await.unwrap().state
}

// ---- filing ---------------------------------------------------------------------------------------------------

#[tokio::test]
async fn happy_path_files_starts_and_finishes() {
    let rig = Rig::new().await;
    let p = rig.printer().clone();
    let spool = rig.spool("PLA", 1000.0).await;
    rig.mgr.load_spool(&spool.id, Some(p.id())).await.unwrap();

    let r = rig.file().await;
    assert_eq!(r.state, Queued);
    // The size comes from the G-code's extruding moves.
    assert_eq!(r.summary.size_mm, Some([80.0, 80.0, 23.8]));
    assert_eq!(rig.mgr.queue().await.unwrap().queue[0].id, r.id);

    let started = rig.mgr.start_next(&p.id(), true, true, true).await.unwrap();
    assert_eq!(started.state, Running);
    assert_eq!(p.uploads.lock().unwrap().len(), 1);
    assert_eq!(p.starts.lock().unwrap()[0], (r.printer_file(), true));

    rig.mgr
        .observe_status(p.set(PrinterState::Printing, Some(0.5)), Ts::now())
        .await
        .unwrap();
    rig.mgr
        .observe_status(p.set(PrinterState::Finished, Some(1.0)), Ts::now())
        .await
        .unwrap();
    assert_eq!(state_of(&rig, &r.id).await, Done);
    let left = rig.mgr.spools().await.unwrap()[0].remaining_g;
    assert!((left - (1000.0 - 42.5)).abs() < 0.01, "{left}");

    let actors: Vec<_> = moves(&rig.store);
    let run = Actor::Agent;
    assert_eq!(
        actors,
        vec![
            (Queued, run),
            (Armed, Actor::Person),
            (Running, Actor::System),
            (Done, Actor::System),
        ]
    );
    let first = &rig.store.events()[2];
    assert!(
        matches!(first, Event::PrintRequestFiled { request } if request.state == Drafted),
        "{first:?}"
    );
}

#[tokio::test]
async fn summary_comes_from_the_report_not_the_agent() {
    let rig = Rig::new().await;
    let r = rig.file().await;
    let s = &r.summary;
    assert_eq!(
        (s.weight_g, s.time_s, s.layers, s.nozzle_c, s.bed_c),
        (42.5, 5400, 120, 220.0, 60.0)
    );
    assert_eq!(s.material, "PLA");
    assert_eq!(s.preset_family, "elegoo-cc2");
    assert_eq!(s.settings["quality"], "standard");
    assert_eq!(rig.analyzer.calls.load(Ordering::SeqCst), 1);
}

#[tokio::test]
async fn failing_report_is_refused_with_its_checks() {
    let rig = Rig::new().await;
    rig.analyzer.report.lock().unwrap().checks.push(Check {
        name: "fits_bed".into(),
        ok: false,
        detail: "x reaches 300 mm".into(),
    });
    let msg = refused(rig.mgr.file_request(rig.new_request().await).await);
    assert!(msg.contains("fits_bed: x reaches 300 mm"), "{msg}");
    assert!(!msg.contains("homes_first"), "{msg}");
    assert!(rig.mgr.list_requests().is_empty());
    assert!(rig.store.events().is_empty());
}

#[tokio::test]
async fn filing_refusals() {
    let rig = Rig::new().await;

    let mut n = rig.new_request().await;
    n.device_id = DeviceId::new();
    not_found(rig.mgr.file_request(n).await);

    let mut n = rig.new_request().await;
    n.gcode.sha256 = "00".repeat(32);
    not_found(rig.mgr.file_request(n).await);

    let mut n = rig.new_request().await;
    n.material = "TPU".into();
    refused(rig.mgr.file_request(n).await);

    let mut n = rig.new_request().await;
    n.title = "  ".into();
    refused(rig.mgr.file_request(n).await);

    let mut n = rig.new_request().await;
    n.preset_family = "bambu-x1".into();
    refused(rig.mgr.file_request(n).await);

    // Nothing to print.
    rig.analyzer.report.lock().unwrap().layers = 0;
    refused(rig.mgr.file_request(rig.new_request().await).await);

    assert!(rig.store.events().is_empty());
}

#[tokio::test]
async fn named_spool_must_match_and_have_enough() {
    let rig = Rig::new().await;
    let petg = rig.spool("PETG", 1000.0).await;
    let small = rig.spool("PLA", 50.0).await; // 42.5 g + 10 g margin does not fit
    let good = rig.spool("pla", 1000.0).await;

    let mut n = rig.new_request().await;
    n.spool_id = Some(SpoolId::new());
    not_found(rig.mgr.file_request(n).await);

    let mut n = rig.new_request().await;
    n.spool_id = Some(petg.id);
    assert!(refused(rig.mgr.file_request(n).await).contains("PETG"));

    let mut n = rig.new_request().await;
    n.spool_id = Some(small.id);
    assert!(refused(rig.mgr.file_request(n).await).contains("50 g left"));

    let mut n = rig.new_request().await;
    n.spool_id = Some(good.id.clone());
    let r = rig.mgr.file_request(n).await.unwrap();
    assert_eq!(r.spool_id, Some(good.id));
}

// ---- filing and starting --------------------------------------------------------------------------------------

#[tokio::test]
async fn filing_only_queues_and_an_agent_can_only_take_out_what_waits() {
    let rig = Rig::new().await;
    let p = rig.printer().clone();
    let port = AgentPrintPort::new(rig.mgr.clone());

    let a = port.file_request(rig.new_request().await).await.unwrap();
    let b = port.file_request(rig.new_request().await).await.unwrap();
    let q = port.queue().await.unwrap();
    let ids: Vec<_> = q.queue.iter().map(|r| &r.id).collect();
    assert_eq!(ids, [&a.id, &b.id], "one queue, in filing order");

    // Being in the queue starts nothing: no tick does, and no start without the person's two confirmations.
    rig.mgr.start_due(in_ms(HOUR)).await;
    refused(rig.mgr.start_next(&p.id(), false, true, false).await);
    refused(rig.mgr.start_request(&a.id, true, false, false).await);
    assert!(p.starts.lock().unwrap().is_empty());

    rig.mgr
        .start_next(&p.id(), true, true, false)
        .await
        .unwrap();
    refused(port.withdraw(&a.id).await);
    refused(rig.mgr.cancel(&a.id, Actor::Agent).await);
    assert_eq!(port.withdraw(&b.id).await.unwrap().state, Cancelled);
    assert_eq!(moves(&rig.store).last(), Some(&(Cancelled, Actor::Agent)));
}

#[tokio::test]
async fn a_log_with_the_old_approval_step_opens_as_one_queue() {
    let rig = Rig::new().await;
    let filed = rig.file().await;
    let approved = rig.file().await;
    let declined = rig.file().await;
    let log = |id: &PrintRequestId, to: &str| {
        let event: Event = serde_json::from_value(serde_json::json!({
            "type": "print_request_moved", "request_id": id, "to": to, "reason": null, "by": {"kind": "person"}
        }))
        .unwrap();
        let stream = StreamId::PrintRequest(id.clone());
        let store = rig.store.clone();
        async move {
            physical_store::EventStore::append(store.as_ref(), &stream, vec![event])
                .await
                .unwrap()
        }
    };
    log(&filed.id, "awaiting_review").await;
    log(&approved.id, "awaiting_review").await;
    log(&approved.id, "approved").await;
    log(&declined.id, "declined").await;

    let queue = rig.reopen().await.queue().await.unwrap().queue;
    let ids: Vec<_> = queue.iter().map(|r| &r.id).collect();
    assert_eq!(ids, [&filed.id, &approved.id]);
}

// ---- queue ----------------------------------------------------------------------------------------------------

#[tokio::test]
async fn removing_takes_out_only_what_waits_in_the_queue() {
    let rig = Rig::new().await;
    let a = rig.file().await;
    let b = rig.file().await;
    schedule(&rig, &b.id).await;

    let removed = rig
        .mgr
        .remove_from_queue(&b.id, Actor::Agent)
        .await
        .unwrap();
    assert_eq!((removed.state, removed.reason), (Cancelled, None));
    assert_eq!(scheduled(&rig).await, 0);
    let q = rig.mgr.queue().await.unwrap();
    assert_eq!(q.queue.iter().map(|r| &r.id).collect::<Vec<_>>(), [&a.id]);

    // Nothing else is touched, above all not a print that has started, whoever asks.
    rig.mgr
        .start_request(&a.id, true, true, false)
        .await
        .unwrap();
    for id in [&a.id, &b.id] {
        let before = state_of(&rig, id).await;
        for by in [Actor::Agent, Actor::Person] {
            refused(rig.mgr.remove_from_queue(id, by).await);
        }
        assert_eq!(state_of(&rig, id).await, before);
    }
    not_found(
        rig.mgr
            .remove_from_queue(&PrintRequestId::new(), Actor::Person)
            .await,
    );
}

#[tokio::test]
async fn reorder_takes_only_a_permutation_of_the_queue() {
    let rig = Rig::new().await;
    let a = rig.file().await;
    let b = rig.file().await;
    let c = rig.file().await;
    let gone = rig.file().await;
    rig.mgr.cancel(&gone.id, Actor::Person).await.unwrap();

    refused(rig.mgr.reorder(vec![a.id.clone(), b.id.clone()]).await);
    refused(
        rig.mgr
            .reorder(vec![
                a.id.clone(),
                b.id.clone(),
                c.id.clone(),
                gone.id.clone(),
            ])
            .await,
    );
    refused(
        rig.mgr
            .reorder(vec![a.id.clone(), a.id.clone(), c.id.clone()])
            .await,
    );

    rig.mgr
        .reorder(vec![c.id.clone(), a.id.clone(), b.id.clone()])
        .await
        .unwrap();
    let q = rig.mgr.queue().await.unwrap();
    let ids: Vec<_> = q.queue.iter().map(|r| r.id.clone()).collect();
    assert_eq!(ids, vec![c.id.clone(), a.id.clone(), b.id.clone()]);

    // The new order decides what prints next, and it survives a restart.
    let started = rig
        .mgr
        .start_next(&rig.printer().id(), true, true, false)
        .await
        .unwrap();
    assert_eq!(started.id, c.id);
    let reopened = rig.reopen().await;
    let ids: Vec<_> = reopened
        .queue()
        .await
        .unwrap()
        .queue
        .iter()
        .map(|r| r.id.clone())
        .collect();
    assert_eq!(ids, vec![a.id, b.id]);
}

// ---- starting -------------------------------------------------------------------------------------------------

#[tokio::test]
async fn start_refuses_without_both_confirmations() {
    let rig = Rig::new().await;
    let r = rig.file().await;
    let p = rig.printer().id();
    refused(rig.mgr.start_next(&p, false, true, false).await);
    refused(rig.mgr.start_next(&p, true, false, false).await);
    refused(rig.mgr.start_next(&p, false, false, false).await);
    assert_eq!(state_of(&rig, &r.id).await, Queued);
    assert!(rig.printer().uploads.lock().unwrap().is_empty());
}

#[tokio::test]
async fn start_refuses_a_busy_or_unknown_printer() {
    let rig = Rig::new().await;
    let r = rig.file().await;
    not_found(
        rig.mgr
            .start_next(&DeviceId::new(), true, true, false)
            .await,
    );
    for s in [
        PrinterState::Printing,
        PrinterState::Offline,
        PrinterState::Error,
        PrinterState::Busy,
    ] {
        rig.printer().set(s, None);
        refused(
            rig.mgr
                .start_next(&rig.printer().id(), true, true, false)
                .await,
        );
    }
    assert_eq!(state_of(&rig, &r.id).await, Queued);
}

#[tokio::test]
async fn one_job_per_printer_and_requests_go_to_their_own_printer() {
    let rig = Rig::with(test_config(), 2).await;
    let first = rig.running().await;
    let second = rig.file().await;
    // The fake still reports Idle, but the manager knows a job is running there.
    let msg = refused(
        rig.mgr
            .start_next(&rig.printer().id(), true, true, false)
            .await,
    );
    assert!(msg.contains(first.id.as_str()), "{msg}");
    assert_eq!(state_of(&rig, &second.id).await, Queued);

    // Nothing is queued for the second printer.
    not_found(
        rig.mgr
            .start_next(&rig.printers[1].id(), true, true, false)
            .await,
    );
    let other = rig.new_request_for(1).await;
    let other = rig.mgr.file_request(other).await.unwrap();
    let s = rig
        .mgr
        .start_next(&rig.printers[1].id(), true, true, false)
        .await
        .unwrap();
    assert_eq!(s.id, other.id);
}

#[tokio::test]
async fn changed_gcode_is_refused_at_start() {
    let rig = Rig::new().await;
    let r = rig.file().await;
    rig.blobs
        .tamper(&r.gcode.sha256, b"G1 X999 ; not what was reviewed\n");
    let msg = refused(
        rig.mgr
            .start_next(&rig.printer().id(), true, true, false)
            .await,
    );
    assert!(msg.contains("SHA-256"), "{msg}");
    assert_eq!(state_of(&rig, &r.id).await, Queued);
    assert!(rig.printer().uploads.lock().unwrap().is_empty());
}

#[tokio::test]
async fn a_failed_upload_goes_back_to_the_front_of_the_queue() {
    let rig = Rig::new().await;
    let r = rig.file().await;
    let other = rig.file().await;
    rig.printer().fail_upload.store(true, Ordering::SeqCst);
    let e = rig
        .mgr
        .start_next(&rig.printer().id(), true, true, false)
        .await;
    assert!(matches!(e, Err(PrintError::Other(_))), "{e:?}");
    let back = rig.mgr.get(&r.id).await.unwrap();
    assert_eq!(back.state, Queued);
    assert!(back.reason.unwrap().contains("connection reset"));
    assert!(rig.printer().starts.lock().unwrap().is_empty());
    let order = rig.mgr.queue().await.unwrap().queue;
    assert_eq!(
        order.iter().map(|q| &q.id).collect::<Vec<_>>(),
        [&r.id, &other.id]
    );

    // The old confirmation is used up. A new one starts it and clears the reason.
    rig.printer().fail_upload.store(false, Ordering::SeqCst);
    refused(rig.mgr.start_request(&r.id, false, true, false).await);
    let again = rig
        .mgr
        .start_request(&r.id, true, true, false)
        .await
        .unwrap();
    assert_eq!((again.state, again.reason), (Running, None));
}

#[tokio::test]
async fn a_start_the_printer_refuses_waits_again_but_an_unanswered_one_does_not() {
    for (answered, state, why) in [(true, Queued, "door open"), (false, Failed, "no answer")] {
        let rig = Rig::new().await;
        let r = rig.file().await;
        let p = rig.printer();
        if answered {
            p.fail_start.store(true, Ordering::SeqCst);
        } else {
            p.lose_start.store(true, Ordering::SeqCst);
        }
        let e = rig.mgr.start_next(&p.id(), true, true, false).await;
        assert!(e.is_err());
        let r = rig.mgr.get(&r.id).await.unwrap();
        assert_eq!(r.state, state);
        assert!(r.reason.unwrap().contains(why));
        assert_eq!(p.uploads.lock().unwrap().len(), 1);
    }
}

/// The first send is still running when another job takes the printer and the person confirms the print again.
#[tokio::test]
async fn a_send_does_not_use_a_later_confirmation() {
    let rig = Rig::new().await;
    let r = rig.file().await;
    let p = rig.printer().clone();
    p.hold_upload.store(true, Ordering::SeqCst);
    let start = || {
        let (mgr, id) = (rig.mgr.clone(), r.id.clone());
        tokio::spawn(async move { mgr.start_request(&id, true, true, false).await })
    };
    let first = start();
    p.upload_entered.notified().await;
    let status = p.set(PrinterState::Printing, Some(0.1));
    rig.mgr.observe_status(status, Ts::now()).await.unwrap();
    assert_eq!(state_of(&rig, &r.id).await, Queued);
    let status = p.set(PrinterState::Finished, Some(1.0));
    rig.mgr.observe_status(status, Ts::now()).await.unwrap();

    let second = start();
    tokio::time::timeout(Duration::from_secs(5), async {
        while state_of(&rig, &r.id).await != Armed {
            tokio::time::sleep(Duration::from_millis(5)).await;
        }
    })
    .await
    .unwrap();
    p.hold_upload.store(false, Ordering::SeqCst);
    p.release_upload.notify_one();
    refused(first.await.unwrap());
    assert_eq!(second.await.unwrap().unwrap().state, Running);
    assert_eq!(p.starts.lock().unwrap().len(), 1);
}

/// The card that asked for the start can disappear (its page is redrawn or closed) while the file is being sent.
#[tokio::test]
async fn a_start_outlives_the_caller_that_asked_for_it() {
    let rig = Rig::new().await;
    let r = rig.file().await;
    let p = rig.printer().clone();
    p.hold_upload.store(true, Ordering::SeqCst);
    let (mgr, id) = (rig.mgr.clone(), r.id.clone());
    let caller = tokio::spawn(async move { mgr.start_request(&id, true, true, false).await });
    p.upload_entered.notified().await;
    caller.abort();
    assert!(caller.await.unwrap_err().is_cancelled());
    assert_eq!(state_of(&rig, &r.id).await, Armed);

    p.release_upload.notify_one();
    tokio::time::timeout(Duration::from_secs(5), async {
        while state_of(&rig, &r.id).await != Running {
            tokio::time::sleep(Duration::from_millis(5)).await;
        }
    })
    .await
    .expect("the start died with its caller");
    assert_eq!(p.starts.lock().unwrap().len(), 1);
}

#[tokio::test]
async fn a_send_that_never_ends_is_given_up_and_frees_the_printer() {
    let config = crate::PrintConfig {
        send_timeout: Duration::from_millis(50),
        ..test_config()
    };
    let rig = Rig::with(config, 1).await;
    let stuck = rig.file().await;
    let next = rig.file().await;
    let p = rig.printer();
    p.hold_upload.store(true, Ordering::SeqCst);
    let e = rig.mgr.start_request(&stuck.id, true, true, false).await;
    assert!(matches!(e, Err(PrintError::Other(_))), "{e:?}");
    let stuck = rig.mgr.get(&stuck.id).await.unwrap();
    assert_eq!(stuck.state, Queued);
    assert!(stuck.reason.unwrap().contains("not done within"));
    assert!(p.starts.lock().unwrap().is_empty());

    p.hold_upload.store(false, Ordering::SeqCst);
    let started = rig.mgr.start_request(&next.id, true, true, false).await;
    assert_eq!(started.unwrap().state, Running);
}

#[tokio::test]
async fn cancel_during_upload_starts_nothing() {
    let rig = Rig::new().await;
    let r = rig.file().await;
    let p = rig.printer().clone();
    p.hold_upload.store(true, Ordering::SeqCst);
    let mgr = rig.mgr.clone();
    let id = p.id();
    let task = tokio::spawn(async move { mgr.start_next(&id, true, true, false).await });
    p.upload_entered.notified().await;
    assert_eq!(state_of(&rig, &r.id).await, Armed);
    rig.mgr.cancel(&r.id, Actor::Person).await.unwrap();
    p.release_upload.notify_one();
    refused(task.await.unwrap());
    assert_eq!(state_of(&rig, &r.id).await, Cancelled);
    assert!(p.starts.lock().unwrap().is_empty());
}

#[tokio::test]
async fn a_printer_taken_during_upload_is_not_sent_a_start() {
    for finished_before_upload in [false, true] {
        let rig = Rig::new().await;
        let r = rig.file().await;
        let p = rig.printer();
        p.hold_upload.store(true, Ordering::SeqCst);
        let mgr = rig.mgr.clone();
        let id = p.id();
        let task = tokio::spawn(async move { mgr.start_next(&id, true, true, false).await });
        p.upload_entered.notified().await;
        let status = p.set(PrinterState::Printing, Some(0.1));
        if finished_before_upload {
            rig.mgr.observe_status(status, Ts::now()).await.unwrap();
            p.set(PrinterState::Finished, Some(1.0));
        }
        p.release_upload.notify_one();
        assert!(task.await.unwrap().is_err());
        assert_eq!(state_of(&rig, &r.id).await, Queued);
        assert!(p.starts.lock().unwrap().is_empty());
    }
}

#[tokio::test]
async fn cancelling_a_running_print_stops_the_printer() {
    let rig = Rig::new().await;
    let r = rig.running().await;
    let c = rig.mgr.cancel(&r.id, Actor::Person).await.unwrap();
    assert_eq!(c.state, Cancelled);
    assert_eq!(rig.printer().stops.load(Ordering::SeqCst), 1);
}

#[tokio::test]
async fn a_stop_reported_by_the_printer_charges_only_what_was_printed() {
    let rig = Rig::new().await;
    let p = rig.printer();
    let spool = rig.spool("PLA", 100.0).await;
    rig.mgr.load_spool(&spool.id, Some(p.id())).await.unwrap();
    let r = rig.running().await;
    let mut stopped = p.set(PrinterState::Finished, Some(0.4));
    stopped.job_cancelled = true;
    rig.mgr.observe_status(stopped, Ts::now()).await.unwrap();
    let restored = rig.reopen().await;
    assert_eq!(restored.get(&r.id).await.unwrap().state, Cancelled);
    // Only a percentage is known: 40% of 42.5 g.
    assert!((restored.spools().await.unwrap()[0].remaining_g - 83.0).abs() < 0.01);
    assert_eq!(p.stops.load(Ordering::SeqCst), 0);
}

#[tokio::test]
async fn start_refuses_when_the_wrong_spool_is_loaded() {
    let rig = Rig::new().await;
    let petg = rig.spool("PETG", 1000.0).await;
    rig.mgr
        .load_spool(&petg.id, Some(rig.printer().id()))
        .await
        .unwrap();
    let r = rig.file().await;
    refused(
        rig.mgr
            .start_next(&rig.printer().id(), true, true, false)
            .await,
    );
    assert_eq!(state_of(&rig, &r.id).await, Queued);
}

#[tokio::test]
async fn an_earlier_print_can_leave_too_little_on_the_named_spool() {
    let rig = Rig::new().await;
    let p = rig.printer();
    let spool = rig.spool("PLA", 90.0).await;
    rig.mgr.load_spool(&spool.id, Some(p.id())).await.unwrap();
    let first = rig.running().await;
    let mut new = rig.new_request().await;
    new.spool_id = Some(spool.id);
    let next = rig.mgr.file_request(new).await.unwrap();
    rig.mgr
        .observe_status(p.set(PrinterState::Finished, Some(1.0)), Ts::now())
        .await
        .unwrap();
    assert_eq!(state_of(&rig, &first.id).await, Done);
    // 47.5 g remains: enough for 42.5 g, but not the 10 g margin.
    let why = refused(rig.mgr.start_request(&next.id, true, true, false).await);
    assert!(why.contains("margin"), "{why}");
    refused(
        rig.mgr
            .schedule_start(&next.id, in_ms(HOUR), true, true, false)
            .await,
    );
    assert_eq!(state_of(&rig, &next.id).await, Queued);
    assert_eq!(p.uploads.lock().unwrap().len(), 1);
}

// ---- replay ---------------------------------------------------------------------------------------------------

#[tokio::test]
async fn reopening_replays_to_identical_state() {
    let rig = Rig::new().await;
    let p = rig.printer().clone();
    let spool = rig.spool("PLA", 500.0).await;
    let spare = rig.spool("PETG", 750.0).await;
    rig.mgr.load_spool(&spool.id, Some(p.id())).await.unwrap();
    let done = rig.running().await;
    rig.mgr
        .observe_status(p.set(PrinterState::Finished, Some(1.0)), Ts::now())
        .await
        .unwrap();
    let a = rig.file().await;
    let b = rig.file().await;
    rig.mgr
        .reorder(vec![b.id.clone(), a.id.clone()])
        .await
        .unwrap();
    let removed = rig.file().await;
    rig.mgr
        .remove_from_queue(&removed.id, Actor::Person)
        .await
        .unwrap();
    rig.file().await;
    rig.mgr.remove_spool(&spare.id).await.unwrap();

    let reopened = rig.reopen().await;
    assert_eq!(*reopened.lock_state(), *rig.mgr.lock_state());
    assert_eq!(
        reopened.queue().await.unwrap().queue,
        rig.mgr.queue().await.unwrap().queue
    );
    assert_eq!(reopened.get(&done.id).await.unwrap().state, Done);
    assert_eq!(reopened.spools().await.unwrap().len(), 1);
    // Reopening wrote nothing.
    let n = rig.store.events().len();
    rig.reopen().await;
    assert_eq!(rig.store.events().len(), n);
}

#[tokio::test]
async fn a_request_armed_at_shutdown_is_failed_on_open() {
    let rig = Rig::new().await;
    let r = rig.file().await;
    use physical_store::EventStore;
    rig.store
        .append(
            &StreamId::PrintRequest(r.id.clone()),
            vec![Event::PrintRequestMoved {
                request_id: r.id.clone(),
                to: Armed,
                reason: None,
                by: Actor::Person,
            }],
        )
        .await
        .unwrap();
    let reopened = rig.reopen().await;
    let r = reopened.get(&r.id).await.unwrap();
    assert_eq!(r.state, Failed);
    assert!(r.reason.unwrap().contains("server stopped"));
}

// ---- watching printers ----------------------------------------------------------------------------------------

#[tokio::test]
async fn state_changes_are_logged_progress_ticks_are_not() {
    let rig = Rig::new().await;
    let p = rig.printer().clone();
    for (s, pr) in [
        (PrinterState::Idle, None),
        (PrinterState::Idle, None),
        (PrinterState::Printing, Some(0.1)),
        (PrinterState::Printing, Some(0.2)),
        (PrinterState::Printing, Some(0.3)),
        (PrinterState::Paused, Some(0.3)),
    ] {
        rig.mgr
            .observe_status(p.set(s, pr), Ts::now())
            .await
            .unwrap();
    }
    let logged: Vec<_> = rig
        .store
        .events()
        .into_iter()
        .filter_map(|e| match e {
            Event::DeviceStateChanged { status } => Some(status.state),
            _ => None,
        })
        .collect();
    assert_eq!(
        logged,
        vec![
            PrinterState::Idle,
            PrinterState::Printing,
            PrinterState::Paused
        ]
    );
}

#[tokio::test]
async fn printer_error_fails_the_running_request() {
    let rig = Rig::new().await;
    let r = rig.running().await;
    let mut s = rig.printer().set(PrinterState::Error, None);
    s.message = Some("nozzle clog".into());
    rig.mgr.observe_status(s, Ts::now()).await.unwrap();
    let r = rig.mgr.get(&r.id).await.unwrap();
    assert_eq!(r.state, Failed);
    assert!(r.reason.unwrap().contains("nozzle clog"));
}

#[tokio::test]
async fn offline_blip_does_not_fail_and_is_flagged_after_the_grace_period() {
    let rig = Rig::new().await;
    let p = rig.printer().clone();
    let r = rig.running().await;
    let t0 = Ts::now();
    rig.mgr
        .observe_status(p.set(PrinterState::Printing, Some(0.4)), t0)
        .await
        .unwrap();
    rig.mgr
        .observe_status(p.set(PrinterState::Offline, None), t0)
        .await
        .unwrap();
    assert_eq!(state_of(&rig, &r.id).await, Running);

    let grace = rig.config.offline_grace.as_millis() as i64;
    let a = rig
        .mgr
        .device_availability_at(&p.id(), Ts(t0.0 + grace - 1))
        .await
        .unwrap();
    assert!(a.attention.is_none());
    assert!(!a.available);
    assert_eq!(a.current.as_ref().map(|c| &c.id), Some(&r.id));
    let a = rig
        .mgr
        .device_availability_at(&p.id(), Ts(t0.0 + grace))
        .await
        .unwrap();
    assert!(a.attention.unwrap().contains("unreachable"));
    assert_eq!(state_of(&rig, &r.id).await, Running);

    // It comes back still printing, then finishes.
    rig.mgr
        .observe_status(
            p.set(PrinterState::Printing, Some(0.7)),
            Ts(t0.0 + grace + 1),
        )
        .await
        .unwrap();
    let a = rig
        .mgr
        .device_availability_at(&p.id(), Ts(t0.0 + grace * 10))
        .await
        .unwrap();
    assert!(a.attention.is_none());
    rig.mgr
        .observe_status(p.set(PrinterState::Finished, Some(1.0)), Ts::now())
        .await
        .unwrap();
    assert_eq!(state_of(&rig, &r.id).await, Done);
}

#[tokio::test]
async fn idle_after_running_is_done_only_near_100_percent() {
    let rig = Rig::new().await;
    let p = rig.printer().clone();

    let r = rig.running().await;
    rig.mgr
        .observe_status(p.set(PrinterState::Printing, Some(0.99)), Ts::now())
        .await
        .unwrap();
    rig.mgr
        .observe_status(p.set(PrinterState::Idle, None), Ts::now())
        .await
        .unwrap();
    assert_eq!(state_of(&rig, &r.id).await, Done);

    let r = rig.running().await;
    rig.mgr
        .observe_status(p.set(PrinterState::Printing, Some(0.5)), Ts::now())
        .await
        .unwrap();
    rig.mgr
        .observe_status(p.set(PrinterState::Idle, None), Ts::now())
        .await
        .unwrap();
    let r = rig.mgr.get(&r.id).await.unwrap();
    assert_eq!(r.state, Failed);
    assert!(r.reason.unwrap().contains("50%"));
}

#[tokio::test]
async fn stale_idle_right_after_start_is_ignored_within_start_grace() {
    let config = crate::PrintConfig {
        start_grace: Duration::from_secs(90),
        ..test_config()
    };
    let rig = Rig::with(config, 1).await;
    let p = rig.printer().clone();
    let r = rig.running().await;
    // The printer still reports its old state.
    rig.mgr
        .observe_status(p.set(PrinterState::Idle, None), r.updated)
        .await
        .unwrap();
    assert_eq!(state_of(&rig, &r.id).await, Running);
    // After the grace period the same report settles it.
    rig.mgr
        .observe_status(p.set(PrinterState::Idle, None), Ts(r.updated.0 + 90_000))
        .await
        .unwrap();
    assert_eq!(state_of(&rig, &r.id).await, Failed);
}

#[tokio::test]
async fn an_ignored_finish_cannot_lend_its_progress_to_the_next_print() {
    let config = crate::PrintConfig {
        start_grace: Duration::from_secs(90),
        ..test_config()
    };
    let rig = Rig::with(config, 1).await;
    let p = rig.printer();
    let r = rig.running().await;
    for (state, progress) in [
        (PrinterState::Finished, Some(1.0)),
        (PrinterState::Printing, None),
        (PrinterState::Idle, None),
    ] {
        rig.mgr
            .observe_status(p.set(state, progress), r.updated)
            .await
            .unwrap();
    }
    assert_eq!(state_of(&rig, &r.id).await, Failed);
}

#[tokio::test]
async fn spawned_watcher_settles_a_running_print() {
    let rig = Rig::new().await;
    let p = rig.printer().clone();
    let spool = rig.spool("PLA", 100.0).await;
    rig.mgr.load_spool(&spool.id, Some(p.id())).await.unwrap();
    let r = rig.running().await;
    // Started: the printer reports the job (with `start_grace` zero, a stale Idle would fail it).
    p.set(PrinterState::Printing, Some(0.1));
    let watchers = rig.mgr.spawn_watchers();
    // Let the supervisor pick the printer up, then finish the job.
    tokio::time::sleep(Duration::from_millis(60)).await;
    p.set(PrinterState::Printing, Some(0.5));
    p.set(PrinterState::Finished, Some(1.0));
    let mut ok = false;
    for _ in 0..100 {
        if state_of(&rig, &r.id).await == Done {
            ok = true;
            break;
        }
        tokio::time::sleep(Duration::from_millis(10)).await;
    }
    drop(watchers);
    assert!(ok, "the watcher did not settle the request");
    let used: Vec<_> = rig
        .store
        .events()
        .into_iter()
        .filter(|e| matches!(e, Event::PrintFilamentUsed { .. }))
        .collect();
    assert_eq!(used.len(), 1);
}

// ---- filament -------------------------------------------------------------------------------------------------

#[tokio::test]
async fn filament_deduction_never_goes_below_zero() {
    let rig = Rig::new().await;
    let p = rig.printer().clone();
    let spool = rig.spool("PLA", 20.0).await; // less than the 42.5 g print
    rig.mgr.load_spool(&spool.id, Some(p.id())).await.unwrap();
    rig.running().await;
    rig.mgr
        .observe_status(p.set(PrinterState::Finished, Some(1.0)), Ts::now())
        .await
        .unwrap();
    assert_eq!(rig.mgr.spools().await.unwrap()[0].remaining_g, 0.0);
    assert!(rig.store.events().iter().any(|e| matches!(
        e,
        Event::PrintFilamentUsed { usage } if usage.grams == Some(42.5)
    )));
}

/// Four layers that use 10, 20, 30 and 40 mm of filament. The sliced weight of the rig's requests is 42.5 g.
const LAYERED: &str = "G28\nM83\n\
    ;LAYER_CHANGE\nG1 Z0.2\nG1 X10 E10\n;LAYER_CHANGE\nG1 Z0.4\nG1 X20 E20\n\
    ;LAYER_CHANGE\nG1 Z0.6\nG1 X30 E30\n;LAYER_CHANGE\nG1 Z0.8\nG1 X40 E40\n";

/// A 1000 g spool in the first printer, and a print of `LAYERED` running from it.
async fn layered_run(rig: &Rig) -> (Spool, PrintRequestId) {
    let spool = rig.spool("PLA", 1000.0).await;
    let p = rig.printer().id();
    rig.mgr.load_spool(&spool.id, Some(p)).await.unwrap();
    let id = start_layered(rig).await;
    (spool, id)
}

async fn start_layered(rig: &Rig) -> PrintRequestId {
    use physical_store::BlobStore;
    let mut new = rig.new_request().await;
    new.gcode = rig.blobs.put(LAYERED.into(), None, None).await.unwrap();
    let r = rig.mgr.file_request(new).await.unwrap();
    rig.mgr
        .start_request(&r.id, true, true, false)
        .await
        .unwrap();
    r.id
}

/// What the printer reports on `layer` of 4, at a percentage that says something else.
fn on_layer(rig: &Rig, state: PrinterState, layer: u32) -> physical_types::device::DeviceStatus {
    let mut s = rig.printer().set(state, Some(0.9));
    s.layer = Some(layer);
    s.total_layers = Some(4);
    s
}

async fn observe(rig: &Rig, s: physical_types::device::DeviceStatus) {
    rig.mgr.observe_status(s, Ts::now()).await.unwrap();
}

async fn left(mgr: &crate::PrintManager, id: &SpoolId) -> f32 {
    let spools = mgr.spools().await.unwrap();
    spools.iter().find(|s| &s.id == id).unwrap().remaining_g
}

fn uses(rig: &Rig) -> Vec<PrintUse> {
    let events = rig.store.events().into_iter();
    events
        .filter_map(|e| match e {
            Event::PrintFilamentUsed { usage } => Some(usage),
            _ => None,
        })
        .collect()
}

#[track_caller]
fn close(got: f32, want: f32) {
    assert!((got - want).abs() < 0.01, "{got} is not {want}");
}

#[tokio::test]
async fn a_print_that_ends_early_is_charged_up_to_its_layer() {
    // Layers 1 and 2 are 30 of the 100 mm.
    let used = 42.5 * 0.3;
    for how in ["stopped on the printer", "cancelled", "error", "idle"] {
        let rig = Rig::new().await;
        let (spool, id) = layered_run(&rig).await;
        observe(&rig, on_layer(&rig, PrinterState::Printing, 2)).await;
        match how {
            "stopped on the printer" => {
                // The counters may be reset by the stop.
                let mut s = on_layer(&rig, PrinterState::Finished, 0);
                s.job_cancelled = true;
                observe(&rig, s).await;
            }
            "cancelled" => {
                rig.mgr.cancel(&id, Actor::Person).await.unwrap();
            }
            "error" => observe(&rig, on_layer(&rig, PrinterState::Error, 2)).await,
            // The last progress seen was 90%, so this did not finish.
            _ => observe(&rig, rig.printer().set(PrinterState::Idle, None)).await,
        }
        assert!(matches!(state_of(&rig, &id).await, Cancelled | Failed));
        close(left(&rig.mgr, &spool.id).await, 1000.0 - used);
        let logged = uses(&rig);
        assert_eq!(logged.len(), 1, "{how}");
        assert_eq!(logged[0].basis, UseBasis::Layer, "{how}");
        assert_eq!(logged[0].reach.layer, Some(2), "{how}");
        assert_eq!(logged[0].spool_id.as_ref(), Some(&spool.id), "{how}");
        // A replay of the log gives the same balance.
        close(left(&*rig.reopen().await, &spool.id).await, 1000.0 - used);
    }
}

#[tokio::test]
async fn how_far_a_print_got_survives_a_restart() {
    let rig = Rig::new().await;
    let (spool, id) = layered_run(&rig).await;
    observe(&rig, on_layer(&rig, PrinterState::Printing, 3)).await;
    // The same layer again is no new row.
    observe(&rig, on_layer(&rig, PrinterState::Printing, 3)).await;
    let rows = rig.store.events();
    let rows = rows
        .iter()
        .filter(|e| matches!(e, Event::PrintProgressed { .. }));
    assert_eq!(rows.count(), 1);

    // The print is gone when the server is back, and the printer says nothing about it.
    let mgr = rig.reopen().await;
    mgr.observe_status(rig.printer().set(PrinterState::Idle, None), Ts::now())
        .await
        .unwrap();
    assert_eq!(mgr.get(&id).await.unwrap().state, Failed);
    close(left(&mgr, &spool.id).await, 1000.0 - 42.5 * 0.6);
}

#[tokio::test]
async fn a_status_about_another_file_says_nothing_about_this_print() {
    let rig = Rig::new().await;
    let (spool, id) = layered_run(&rig).await;
    let mut old = on_layer(&rig, PrinterState::Printing, 4);
    old.job_file = Some("something-else.gcode".into());
    observe(&rig, old).await;
    rig.printer().set(PrinterState::Idle, None);
    rig.mgr.cancel(&id, Actor::Person).await.unwrap();
    // Unknown is logged as unknown, not as zero, and nothing is guessed.
    assert_eq!(left(&rig.mgr, &spool.id).await, 1000.0);
    assert_eq!(uses(&rig)[0].basis, UseBasis::Unknown);
    assert_eq!(uses(&rig)[0].grams, None);
    let h = rig.mgr.spool_history(&spool.id).await.unwrap();
    assert_eq!(h.unknown_prints, 1);
}

#[tokio::test]
async fn use_is_logged_without_a_spool_and_a_queued_print_uses_nothing() {
    let rig = Rig::new().await;
    start_layered(&rig).await;
    observe(&rig, on_layer(&rig, PrinterState::Finished, 4)).await;
    assert_eq!(uses(&rig).len(), 1);
    assert_eq!(uses(&rig)[0].spool_id, None);
    assert_eq!(uses(&rig)[0].grams, Some(42.5));

    let waiting = rig.file().await;
    rig.mgr.cancel(&waiting.id, Actor::Agent).await.unwrap();
    assert_eq!(uses(&rig).len(), 1);
}

#[tokio::test]
async fn a_weight_set_by_hand_replaces_the_estimate() {
    let rig = Rig::new().await;
    let (spool, id) = layered_run(&rig).await;
    let set = |g: f32| {
        rig.mgr
            .set_spool_weight(&spool.id, g, Some(" scale ".into()), Actor::Person)
    };
    let why = refused(set(500.0).await);
    assert!(why.contains("after the print ends"), "{why}");
    observe(&rig, on_layer(&rig, PrinterState::Finished, 4)).await;
    assert_eq!(state_of(&rig, &id).await, Done);

    for bad in [-1.0, 1000.5, f32::NAN, f32::INFINITY] {
        refused(set(bad).await);
    }
    assert_eq!(set(640.0).await.unwrap().remaining_g, 640.0);
    not_found(
        rig.mgr
            .set_spool_weight(&SpoolId::new(), 1.0, None, Actor::Person)
            .await,
    );
    assert_eq!(left(&*rig.reopen().await, &spool.id).await, 640.0);

    // The next print counts from the new figure.
    start_layered(&rig).await;
    observe(&rig, on_layer(&rig, PrinterState::Printing, 1)).await;
    let mut stopped = on_layer(&rig, PrinterState::Finished, 1);
    stopped.job_cancelled = true;
    observe(&rig, stopped).await;
    rig.mgr.load_spool(&spool.id, None).await.unwrap();
    rig.mgr.remove_spool(&spool.id).await.unwrap();

    // The log tells the whole story, also of a removed spool.
    let h = rig.mgr.spool_history(&spool.id).await.unwrap();
    let balances: Vec<f32> = h.entries.iter().map(|e| e.remaining_g).collect();
    for (got, want) in balances
        .iter()
        .zip([1000.0, 1000.0, 957.5, 640.0, 635.75, 635.75, 635.75])
    {
        close(*got, want);
    }
    assert_eq!(balances.len(), 7);
    assert_eq!(
        h.entries[3].change,
        SpoolChange::Weighed {
            previous_g: 957.5,
            note: Some("scale".into()),
            by: Actor::Person
        }
    );
    assert_eq!(h.entries[6].change, SpoolChange::Removed);
    close(h.recalculated_g, 635.75);
    assert_eq!(h.unknown_prints, 0);
    not_found(rig.mgr.spool_history(&SpoolId::new()).await);
}

#[tokio::test]
async fn a_history_recalculates_wrong_grams_and_keeps_them_when_the_file_is_gone() {
    use physical_store::EventStore;
    let rig = Rig::new().await;
    let (spool, id) = layered_run(&rig).await;
    rig.mgr.cancel(&id, Actor::Person).await.unwrap();
    // A row whose grams were worked out badly, with the right facts next to them.
    let request_id = start_layered(&rig).await;
    let usage = PrintUse {
        request_id: request_id.clone(),
        device_id: rig.printer().id(),
        spool_id: Some(spool.id.clone()),
        reach: PrintReach {
            layer: Some(2),
            total_layers: Some(4),
            progress: Some(0.9),
        },
        basis: UseBasis::Layer,
        grams: Some(40.0),
    };
    rig.store
        .append(
            &StreamId::PrintRequest(request_id),
            vec![Event::PrintFilamentUsed { usage }],
        )
        .await
        .unwrap();
    let h = rig.mgr.spool_history(&spool.id).await.unwrap();
    close(h.spool.remaining_g, 960.0);
    close(h.recalculated_g, 1000.0 - 42.5 * 0.3);

    let sha = rig.mgr.get(&id).await.unwrap().gcode.sha256;
    rig.blobs.tamper(&sha, b"damaged");
    let h = rig.mgr.spool_history(&spool.id).await.unwrap();
    close(h.recalculated_g, 960.0);
}

#[tokio::test]
async fn stopped_prints_of_an_old_log_are_worked_out_from_the_printers_last_status() {
    use physical_store::EventStore;
    for told in [true, false] {
        let rig = Rig::new().await;
        let (spool, id) = layered_run(&rig).await;
        // What an older server wrote: the printer stopped, and the print moved on without a word about filament.
        let mut status = on_layer(&rig, PrinterState::Finished, 2);
        status.job_cancelled = true;
        status.job_file = told.then(|| "bracket.gcode".into());
        rig.store
            .append(
                &StreamId::PrintRequest(id.clone()),
                vec![
                    Event::DeviceStateChanged { status },
                    Event::PrintRequestMoved {
                        request_id: id,
                        to: Cancelled,
                        reason: Some("stopped on the printer".into()),
                        by: Actor::System,
                    },
                    Event::FilamentUsed {
                        spool_id: spool.id.clone(),
                        grams: 10.0,
                        request_id: None,
                    },
                ],
            )
            .await
            .unwrap();
        let mgr = rig.reopen().await;
        close(left(&mgr, &spool.id).await, 990.0);
        let h = mgr.spool_history(&spool.id).await.unwrap();
        close(
            h.recalculated_g,
            if told { 990.0 - 42.5 * 0.3 } else { 990.0 },
        );
        assert_eq!(h.unknown_prints, if told { 0 } else { 1 });
    }
}

#[tokio::test]
async fn one_spool_per_printer_and_one_printer_per_spool() {
    let rig = Rig::with(test_config(), 2).await;
    let (p0, p1) = (rig.printers[0].id(), rig.printers[1].id());
    let a = rig.spool("PLA", 1000.0).await;
    let b = rig.spool("PLA", 1000.0).await;

    rig.mgr.load_spool(&a.id, Some(p0.clone())).await.unwrap();
    rig.mgr.load_spool(&b.id, Some(p0.clone())).await.unwrap();
    let loaded_in = |rig: &Rig| {
        let st = rig.mgr.lock_state();
        (
            st.spools[&a.id].loaded_in.clone(),
            st.spools[&b.id].loaded_in.clone(),
        )
    };
    assert_eq!(loaded_in(&rig), (None, Some(p0.clone())));

    // Moving a spool to another printer takes it out of the first.
    rig.mgr.load_spool(&b.id, Some(p1.clone())).await.unwrap();
    assert_eq!(loaded_in(&rig), (None, Some(p1.clone())));
    rig.mgr.load_spool(&b.id, None).await.unwrap();
    assert_eq!(loaded_in(&rig), (None, None));

    not_found(rig.mgr.load_spool(&SpoolId::new(), Some(p0.clone())).await);
    not_found(rig.mgr.load_spool(&a.id, Some(DeviceId::new())).await);
    not_found(rig.mgr.remove_spool(&SpoolId::new()).await);

    let avail = rig.mgr.device_availability(&p1).await.unwrap();
    assert!(avail.available && avail.loaded_spool.is_none());
}

#[tokio::test]
async fn spools_cannot_change_under_a_running_print() {
    let rig = Rig::new().await;
    let p = rig.printer().id();
    let a = rig.spool("PLA", 1000.0).await;
    let b = rig.spool("PLA", 1000.0).await;
    rig.mgr.load_spool(&a.id, Some(p.clone())).await.unwrap();
    rig.running().await;
    refused(rig.mgr.load_spool(&b.id, Some(p.clone())).await);
    refused(rig.mgr.load_spool(&a.id, None).await);
    refused(rig.mgr.remove_spool(&a.id).await);
    rig.mgr.remove_spool(&b.id).await.unwrap();
}

#[tokio::test]
async fn add_spool_validates_input() {
    let rig = Rig::new().await;
    use physical_types::api::v1::AddSpool;
    let base = AddSpool {
        material: "PLA".into(),
        color: "red".into(),
        brand: None,
        diameter_mm: None,
        initial_g: 1000.0,
    };
    refused(
        rig.mgr
            .add_spool(AddSpool {
                material: " ".into(),
                ..base.clone()
            })
            .await,
    );
    refused(
        rig.mgr
            .add_spool(AddSpool {
                initial_g: 0.0,
                ..base.clone()
            })
            .await,
    );
    let s = rig.mgr.add_spool(base).await.unwrap();
    assert_eq!((s.diameter_mm, s.remaining_g), (1.75, 1000.0));
}

#[tokio::test]
async fn availability_reports_next_and_queued() {
    let rig = Rig::new().await;
    let p = rig.printer().id();
    let a = rig.file().await;
    rig.file().await;
    let av = rig.mgr.device_availability(&p).await.unwrap();
    assert!(av.available);
    assert_eq!(av.queued, 2);
    assert_eq!(av.next.map(|r| r.id), Some(a.id));
    assert_eq!(rig.mgr.waiting_count(), 2);
    not_found(rig.mgr.device_availability(&DeviceId::new()).await);
}

// ---- the queue: later starts and starts on the printer ----------------------------------------------------------

fn in_ms(ms: i64) -> Ts {
    Ts(Ts::now().0 + ms)
}

const HOUR: i64 = 3_600_000;

async fn schedule(rig: &Rig, id: &PrintRequestId) -> Ts {
    let at = in_ms(HOUR);
    rig.mgr
        .schedule_start(id, at, true, true, false)
        .await
        .unwrap();
    at
}

async fn scheduled(rig: &Rig) -> usize {
    rig.mgr.queue().await.unwrap().scheduled.len()
}

/// The printer reports a job running `file`, as when a person starts it on the printer's screen.
async fn printing_file(rig: &Rig, file: &str) {
    let mut s = rig.printer().set(PrinterState::Printing, Some(0.1));
    s.job_file = Some(file.into());
    rig.mgr.observe_status(s, Ts::now()).await.unwrap();
}

#[tokio::test]
async fn a_scheduled_start_waits_for_its_time_and_survives_a_restart() {
    let rig = Rig::new().await;
    let r = rig.file().await;
    let at = schedule(&rig, &r.id).await;
    let mgr = rig.reopen().await;
    assert_eq!(mgr.queue().await.unwrap().scheduled[0].at, at);

    mgr.start_due(Ts(at.0 - 1)).await;
    assert!(rig.printer().starts.lock().unwrap().is_empty());
    mgr.start_due(at).await;
    assert_eq!(mgr.get(&r.id).await.unwrap().state, Running);
    assert!(mgr.queue().await.unwrap().scheduled.is_empty());
}

#[tokio::test]
async fn disabling_queue_automation_calls_off_saved_starts_without_losing_the_queue() {
    let mut rig = Rig::new().await;
    let r = rig.file().await;
    let at = schedule(&rig, &r.id).await;
    rig.config.queue_automation = false;
    let disabled = rig.reopen().await;
    disabled.stage_queue().await;
    disabled.start_due(at).await;
    refused(disabled.schedule_start(&r.id, at, true, true, false).await);
    assert!(rig.printer().uploads.lock().unwrap().is_empty());
    rig.config.queue_automation = true;
    let restored = rig.reopen().await;
    restored.start_due(at).await;
    assert_eq!(restored.queue().await.unwrap().queue[0].id, r.id);
    assert!(restored.queue().await.unwrap().scheduled.is_empty());
    assert!(rig.printer().starts.lock().unwrap().is_empty());
}

#[tokio::test]
async fn a_scheduled_start_takes_the_request_that_was_confirmed() {
    let rig = Rig::new().await;
    let first = rig.file().await;
    let second = rig.file().await;
    let at = schedule(&rig, &second.id).await;
    rig.mgr.start_due(at).await;
    assert_eq!(state_of(&rig, &second.id).await, Running);
    assert_eq!(state_of(&rig, &first.id).await, Queued);
}

#[tokio::test]
async fn a_scheduled_start_needs_the_words_a_future_time_and_a_free_bed() {
    let rig = Rig::new().await;
    let r = rig.file().await;
    let later = in_ms(HOUR);
    refused(
        rig.mgr
            .schedule_start(&r.id, later, false, true, false)
            .await,
    );
    refused(
        rig.mgr
            .schedule_start(&r.id, in_ms(-1), true, true, false)
            .await,
    );
    refused(
        rig.mgr
            .schedule_start(&r.id, in_ms(100 * HOUR), true, true, false)
            .await,
    );
    rig.printer().set(PrinterState::Printing, Some(0.5));
    let why = refused(
        rig.mgr
            .schedule_start(&r.id, later, true, true, false)
            .await,
    );
    assert!(why.contains("bed is not clear"), "{why}");
    assert_eq!(scheduled(&rig).await, 0);
}

#[tokio::test]
async fn a_scheduled_start_is_dropped_when_the_bed_is_used_first() {
    let rig = Rig::new().await;
    let r = rig.file().await;
    schedule(&rig, &r.id).await;
    let uses = rig.mgr.bed_uses(&rig.printer().id());
    printing_file(&rig, "something-from-the-usb-stick.gcode").await;
    assert_eq!(scheduled(&rig).await, 0);
    assert_eq!(state_of(&rig, &r.id).await, Queued);
    assert_eq!(rig.mgr.bed_uses(&rig.printer().id()), uses + 1);
    // The same job going on is the same use of the bed.
    printing_file(&rig, "something-from-the-usb-stick.gcode").await;
    assert_eq!(rig.mgr.bed_uses(&rig.printer().id()), uses + 1);
}

#[tokio::test]
async fn a_job_seen_only_by_the_queue_invalidates_the_scheduled_start() {
    for during_staging in [false, true] {
        let rig = Rig::new().await;
        let r = rig.file().await;
        let at = schedule(&rig, &r.id).await;
        // No watcher tick between this poll and the next: the bed is no longer known clear.
        rig.printer().set(PrinterState::Printing, Some(0.9));
        if during_staging {
            rig.mgr.stage_queue().await;
        } else {
            rig.mgr.start_due(at).await;
        }
        rig.printer().set(PrinterState::Finished, Some(1.0));
        rig.mgr.start_due(Ts(at.0 + 5_000)).await;
        assert!(rig.printer().starts.lock().unwrap().is_empty());
        assert_eq!(scheduled(&rig).await, 0);
        assert_eq!(state_of(&rig, &r.id).await, Queued);
    }
}

#[tokio::test]
async fn a_scheduled_start_is_dropped_when_another_print_is_started_or_the_request_goes() {
    let rig = Rig::new().await;
    let first = rig.file().await;
    let second = rig.file().await;
    schedule(&rig, &second.id).await;
    rig.mgr
        .start_request(&first.id, true, true, false)
        .await
        .unwrap();
    assert_eq!(scheduled(&rig).await, 0);

    rig.mgr
        .observe_status(
            rig.printer().set(PrinterState::Finished, Some(1.0)),
            Ts::now(),
        )
        .await
        .unwrap();
    schedule(&rig, &second.id).await;
    rig.mgr.cancel(&second.id, Actor::Person).await.unwrap();
    assert_eq!(scheduled(&rig).await, 0);
}

#[tokio::test]
async fn a_scheduled_start_far_past_its_time_is_dropped_not_started() {
    let rig = Rig::new().await;
    let r = rig.file().await;
    let at = schedule(&rig, &r.id).await;
    rig.printer().set(PrinterState::Offline, None);
    rig.mgr.start_due(at).await;
    assert_eq!(
        scheduled(&rig).await,
        1,
        "tried again while the window is open"
    );
    rig.printer().set(PrinterState::Idle, None);
    rig.mgr.start_due(Ts(at.0 + HOUR)).await;
    assert_eq!(scheduled(&rig).await, 0);
    assert_eq!(state_of(&rig, &r.id).await, Queued);
    assert!(rig.printer().starts.lock().unwrap().is_empty());
}

#[tokio::test]
async fn queued_files_are_put_on_the_free_printer_once() {
    let rig = Rig::new().await;
    let a = rig.file().await;
    let b = rig.file().await;
    rig.printer().set(PrinterState::Printing, Some(0.5));
    rig.mgr.stage_queue().await;
    assert!(rig.printer().uploads.lock().unwrap().is_empty());

    rig.printer().set(PrinterState::Finished, Some(1.0));
    rig.mgr.stage_queue().await;
    rig.mgr.stage_queue().await;
    let names: Vec<String> = rig
        .printer()
        .uploads
        .lock()
        .unwrap()
        .iter()
        .map(|(n, _)| n.clone())
        .collect();
    assert_eq!(names, [a.printer_file(), b.printer_file()]);
    assert_eq!(rig.mgr.queue().await.unwrap().on_printer, [a.id, b.id]);
    assert!(rig.printer().starts.lock().unwrap().is_empty());
}

#[tokio::test]
async fn staging_rechecks_the_queue_and_printer_between_files() {
    for printer_taken in [false, true] {
        let rig = Rig::new().await;
        let a = rig.file().await;
        let b = rig.file().await;
        let c = rig.file().await;
        let p = rig.printer();
        p.hold_upload.store(true, Ordering::SeqCst);
        let mgr = rig.mgr.clone();
        let stage = tokio::spawn(async move { mgr.stage_queue().await });
        p.upload_entered.notified().await;
        rig.mgr.cancel(&b.id, Actor::Person).await.unwrap();
        if printer_taken {
            p.set(PrinterState::Printing, Some(0.1));
        }
        p.hold_upload.store(false, Ordering::SeqCst);
        p.release_upload.notify_one();
        stage.await.unwrap();
        let mut expected = vec![a.printer_file()];
        if !printer_taken {
            expected.push(c.printer_file());
        }
        let uploads = p.uploads.lock().unwrap();
        let names: Vec<_> = uploads.iter().map(|(name, _)| name.as_str()).collect();
        assert_eq!(names, expected);
        assert!(p.starts.lock().unwrap().is_empty());
    }
}

#[tokio::test]
async fn a_queued_file_started_on_the_printer_runs_as_that_request() {
    let rig = Rig::new().await;
    let a = rig.file().await;
    let b = rig.file().await;
    printing_file(&rig, &b.printer_file()).await;
    assert_eq!(state_of(&rig, &b.id).await, Running);
    assert_eq!(state_of(&rig, &a.id).await, Queued);
    assert!(moves(&rig.store).contains(&(Armed, Actor::Person)));
    assert!(rig.printer().starts.lock().unwrap().is_empty());

    rig.mgr
        .observe_status(
            rig.printer().set(PrinterState::Finished, Some(1.0)),
            Ts::now(),
        )
        .await
        .unwrap();
    assert_eq!(state_of(&rig, &b.id).await, Done);
}

#[tokio::test]
async fn a_file_name_stays_clean_and_is_numbered_only_when_taken() {
    let rig = Rig::new().await;
    let names = ["bracket.gcode", "bracket-2.gcode", "bracket-3.gcode"];

    let a = rig.file().await;
    assert_eq!(a.printer_file(), names[0]);
    let b = rig.file().await;
    assert_eq!(b.printer_file(), names[1]);

    // Once queued its file may be on the printer, so the name stays taken, also after a restart.
    rig.mgr.cancel(&a.id, Actor::Person).await.unwrap();
    let new = rig.new_request().await;
    let c = rig.reopen().await.file_request(new).await.unwrap();
    assert_eq!(c.printer_file(), names[2]);
}

#[test]
fn a_request_filed_without_a_file_name_keeps_its_old_one() {
    let name = |title: &str, id: &str| {
        let mut r: physical_types::printing::PrintRequest = serde_json::from_value(serde_json::json!({
            "id": id, "device_id": "d", "title": title, "note": "", "model": null,
            "gcode": {"sha256": "a", "size": 1, "name": null, "media_type": null},
            "summary": {"weight_g": 1.0, "time_s": 1, "layers": 1, "material": "PLA", "nozzle_c": 1.0,
                        "bed_c": 1.0, "preset_family": "x"},
            "spool_id": null, "state": "approved", "created": 0, "updated": 0, "reason": null
        }))
        .unwrap();
        r.note.clear();
        r.printer_file()
    };
    assert_eq!(
        name("Pencil (136 mm, black PLA)", "preq_0123abcdef"),
        "pencil-136-mm-black-pla-abcdef.gcode"
    );
    assert_eq!(name("🥚", "preq_0123abcdef"), "print-abcdef.gcode");
    assert!(name(&"long ".repeat(40), "preq_0123abcdef").len() <= 53);
}

#[tokio::test]
async fn stale_start_blocked_reason_is_cleared_for_a_new_schedule() {
    let rig = Rig::new().await;
    let a = rig.file().await;
    let b = rig.file().await;
    let at1 = schedule(&rig, &a.id).await;
    rig.printer().set(PrinterState::Offline, None);
    rig.mgr.start_due(at1).await;

    // Replacing the schedule clears the old blocked reason; if the new schedule misses its window
    // without being retried, it reports that the server was not running rather than the old error.
    let at2 = in_ms(2 * HOUR);
    rig.mgr
        .schedule_start(&b.id, at2, true, true, false)
        .await
        .unwrap();
    rig.mgr.start_due(Ts(at2.0 + HOUR)).await;
    let reasons: Vec<String> = physical_store::EventStore::read_all(rig.store.as_ref(), 0, 100)
        .await
        .unwrap()
        .into_iter()
        .filter_map(|e| match e.event {
            Event::PrintStartUnscheduled { reason, .. } => Some(reason),
            _ => None,
        })
        .collect();
    assert!(
        reasons
            .last()
            .is_some_and(|r| r.contains("the server was not running then")),
        "{reasons:?}"
    );
}

#[tokio::test]
async fn only_a_print_filed_with_a_time_lapse_is_recorded() {
    for asked in [false, true] {
        let rig = Rig::new().await;
        let new = crate::NewPrintRequest {
            time_lapse: asked,
            ..rig.new_request().await
        };
        let r = rig.mgr.file_request(new).await.unwrap();
        assert_eq!(r.time_lapse, asked);
        assert!(
            rig.printer().time_lapse_starts.lock().unwrap().is_empty(),
            "filing records and starts nothing"
        );
        rig.mgr
            .start_next(&rig.printer().id(), true, true, false)
            .await
            .unwrap();
        assert_eq!(*rig.printer().time_lapse_starts.lock().unwrap(), [asked]);
    }
}
