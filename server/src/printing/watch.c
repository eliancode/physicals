// Watching printers: logs state changes, and settles a running request from what its printer reports.
//
// The rules for a running request, from the printer's state:
// - finished -> done, or cancelled for a reported stop.
// - error -> failed, with the printer's message.
// - idle without a finished first -> done only if the last progress seen was about 100%, else failed.
// - offline -> nothing. The request stays running; after offline_grace the printer is flagged in its availability. A
//   blip must not fail a print that is still going.
// However it ends, what it used is deducted from the spool (filament.c).
//
// A printer that starts a job the server did not send is looked at too: if the file is a queued request's, a person
// started it on the printer and that request is now running. Anything else only means the bed is in use, so a
// scheduled start is dropped.
//
// Idle and finished are ignored for a moment after a job starts (start_grace) because the printer may still be
// reporting the previous state.
#include "printing/internal.h"

#include <math.h>
#include <poll.h>
#include <stdatomic.h>

// Marks a queued request as running because a person started it on the printer's screen.
static bool started_on_screen(PrintManager *m, Arena *a, Str device_id, Str id, Err *err) {
    log_info("request %.*s: a person started this queued print on the printer", STR_ARG(id));
    if (!pm_move(m, a, id, PRINT_ARMED, STR_NONE, ACTOR_PERSON, err)) return false;
    if (!pm_move(m, a, id, PRINT_RUNNING, STR_NONE, ACTOR_SYSTEM, err)) return false;
    pm_reset_run(m, device_id);
    return true;
}

// The queued request whose file has this name on the printer.
static Str queued_with_file(PrintManager *m, Arena *a, Str device_id, Str file) {
    Str found = STR_NONE;
    lock(&m->view);
    list_for(Str, id, &m->state.order) {
        const Rec *rec = state_request(&m->state, *id);
        if (rec && str_eq(rec->r.device_id, device_id) && str_eq(printer_file(a, &rec->r), file)) {
            found = str_dup(a, rec->r.id);
            break;
        }
    }
    unlock(&m->view);
    return found;
}

// The printer has a job. If the server did not send it, find out whether a person started a queued file on the
// printer's screen. Callers hold `cmd`.
static bool job_seen(PrintManager *m, Arena *a, const DeviceStatus *status, Err *err) {
    Str device_id = status->device_id;
    lock(&m->view);
    const Rec *active = state_active_on(&m->state, device_id);
    bool ours = active && (active->r.state == PRINT_RUNNING || status->state == PRINTER_PREPARING);
    Str armed = active ? str_dup(a, active->r.id) : STR_NONE;
    unlock(&m->view);
    if (ours) return true;
    // Armed means start has not been sent yet. A print seen now used the confirmed bed, even if it has already
    // finished by the time our upload returns.
    if (str_is_some(armed) &&
        !pm_back_to_queue(m, a, armed, S("another job used the printer during upload; check the bed"), err))
        return false;

    lock(&m->view);
    const DevRun *run = pm_run_find(m, device_id);
    bool was_in_job = run && run->in_job;
    unlock(&m->view);
    if (!was_in_job) pm_use_bed(m, device_id);

    if (str_is_some(status->job_file)) {
        ptrdiff_t slash = str_rfind_char(status->job_file, '/');
        Str file = slash < 0 ? status->job_file : str_from_pos(status->job_file, (size_t)slash + 1);
        Str id = queued_with_file(m, a, device_id, file);
        if (str_is_some(id) && !started_on_screen(m, a, device_id, id, err)) return false;
    }
    return pm_drop_schedule(
        m, a, device_id,
        S("the printer started a job before the scheduled time, so the bed is no longer known to be clear"), nullptr,
        nullptr, err);
}

// Takes the report into what is known about the printer. True: it has been seen working since the job started.
static bool remember(PrintManager *m, const DeviceStatus *status, Ts now) {
    lock(&m->view);
    DevRun *run = pm_run(m, status->device_id);
    PrinterState state = status->state;
    if (state == PRINTER_OFFLINE) {
        if (!run->offline) {
            run->offline = true;
            run->offline_since = now;
        }
    } else {
        run->offline = false;
        run->offline_warned = false;
        // Idle/finished can still carry the previous job's 100% during start_grace.
        if (pm_has_job(state) && status->progress.has) run->last_progress = status->progress;
        run->in_job = pm_has_job(state);
    }
    if (pm_has_job(state) || state == PRINTER_BUSY) run->saw_active = true;
    bool saw_active = run->saw_active;
    unlock(&m->view);
    return saw_active;
}

static bool went_idle(PrintManager *m, Arena *a, const PrintRequest *request, Err *err) {
    lock(&m->view);
    const DevRun *run = pm_run_find(m, request->device_id);
    OptF32 progress = run ? run->last_progress : (OptF32){};
    unlock(&m->view);
    if (progress.has && progress.v >= m->config.done_progress)
        return pm_end_run(m, a, request, PRINT_DONE, STR_NONE, ACTOR_SYSTEM, err);
    Str at = S("an unknown progress");
    if (progress.has) {
        float percent = progress.v * 100.0F;
        at = isnan(percent) ? S("NaN%") : str_fmt(a, "%.0f%%", (double)percent);
    }
    Str why = str_fmt(a, "the printer went idle at %.*s without reporting the job finished", STR_ARG(at));
    return pm_end_run(m, a, request, PRINT_FAILED, why, ACTOR_SYSTEM, err);
}

// Settles the request running on the printer from one report.
static bool settle(PrintManager *m, Arena *a, const PrintRequest *request, const DeviceStatus *status, bool settled,
                   Err *err) {
    switch (status->state) {
    case PRINTER_PRINTING:
    case PRINTER_PAUSED: pm_note_reach(m, a, request, status); return pm_checkpoint(m, a, request, err);
    case PRINTER_ERROR: {
        pm_note_reach(m, a, request, status);
        Str why = str_is_some(status->message) ? status->message : S("the printer reported an error");
        Str reason = str_fmt(a, "the printer reported an error: %.*s", STR_ARG(why));
        return pm_end_run(m, a, request, PRINT_FAILED, reason, ACTOR_SYSTEM, err);
    }
    case PRINTER_FINISHED:
        if (!settled) return true;
        if (!status->job_cancelled) return pm_end_run(m, a, request, PRINT_DONE, STR_NONE, ACTOR_SYSTEM, err);
        pm_note_reach(m, a, request, status);
        return pm_end_run(m, a, request, PRINT_CANCELLED, S("stopped on the printer"), ACTOR_SYSTEM, err);
    case PRINTER_IDLE: return !settled || went_idle(m, a, request, err);
    case PRINTER_OFFLINE:
    case PRINTER_PREPARING:
    case PRINTER_BUSY: return true;
    }
    return true;
}

void pm_saw(PrintManager *m, Str device_id, const DeviceStatus *status) {
    int64_t now = pm_reach_now(m);
    lock(&m->view);
    state_bed_sees(&m->state, device_id, status, now);
    unlock(&m->view);
}

bool pm_scheduled_spent(PrintManager *m, Str device_id) {
    lock(&m->view);
    bool spent = state_bed(&m->state, device_id)->scheduled.spent;
    unlock(&m->view);
    return spent;
}

static bool observe_locked(PrintManager *m, Arena *a, const DeviceStatus *status, Ts now, Err *err) {
    pm_saw(m, status->device_id, status); // first: it counts even if it cannot be written down
    lock(&m->view);
    const DeviceSeen *seen = state_device(&m->state, status->device_id);
    bool changed = !seen || seen->state != status->state;
    unlock(&m->view);
    if (changed) {
        Event e = {.type = EVENT_DEVICE_STATE_CHANGED, .device_state_changed = {*status}};
        if (!pm_commit(m, a, (StreamId){STREAM_DEVICE, status->device_id}, &e, 1, err)) return false;
    }
    if (pm_has_job(status->state) && !job_seen(m, a, status, err)) return false;
    // A job that ran unseen: only its end shows. job_seen has dealt with one that is still on.
    if (pm_scheduled_spent(m, status->device_id) &&
        !pm_drop_schedule(m, a, status->device_id, S(SPENT_SCHEDULED), nullptr, nullptr, err))
        return false;
    bool saw_active = remember(m, status, now);

    PrintRequest request = {};
    lock(&m->view);
    const Rec *running = state_running_on(&m->state, status->device_id);
    if (running) type_copy(a, &T_PRINT_REQUEST, &request, &running->r);
    unlock(&m->view);
    if (!running) return true;
    int64_t since_start;
    if (__builtin_sub_overflow(now, request.updated, &since_start)) since_start = INT64_MAX;
    bool settled = saw_active || since_start >= m->config.start_grace;
    return settle(m, a, &request, status, settled, err);
}

// A job that is not ours was seen but could not be written down. The bed was used all the same: count it, so that no
// confirmation given before it starts anything.
static void count_unrecorded_use(PrintManager *m, const DeviceStatus *status) {
    lock(&m->view);
    const Rec *active = state_active_on(&m->state, status->device_id);
    bool ours = active && (active->r.state == PRINT_RUNNING || status->state == PRINTER_PREPARING);
    if (!ours) pm_run(m, status->device_id)->bed_uses++;
    unlock(&m->view);
}

bool pm_observe(PrintManager *m, Arena *a, const DeviceStatus *status, Ts now, Err *err) {
    lock(&m->cmd);
    bool ok = observe_locked(m, a, status, now, err);
    if (!ok && pm_has_job(status->state)) count_unrecorded_use(m, status);
    unlock(&m->cmd);
    return ok;
}

void print_observe_status(PrintManager *m, const DeviceStatus *s, Ts now) {
    Arena *a = arena_new();
    Err err = {};
    if (!pm_observe(m, a, s, now, &err)) {
        Str why = print_error_text(a, &err);
        log_warn("device %.*s: handling printer status failed: %.*s", STR_ARG(s->device_id), STR_ARG(why));
    }
    arena_free(a);
}

bool pm_refresh_device(PrintManager *m, Arena *a, Str device_id, Err *err) {
    Printer *printer = pm_printer(m, a, device_id, err);
    if (!printer) return false;
    DeviceStatus status = {};
    Err device = {};
    bool answered = printer_status(printer, a, &status, &device);
    printer_unref(printer);
    if (!answered) {
        pm_saw(m, device_id, nullptr);
        return pm_device_error(a, err, &device);
    }
    return pm_observe(m, a, &status, now_ms(), err);
}

bool print_refresh_device(PrintManager *m, Str device_id) {
    Arena *a = arena_new();
    Err err = {};
    bool ok = pm_refresh_device(m, a, device_id, &err);
    arena_free(a);
    return ok;
}

// Warn once when a printer has been offline during a run for longer than the grace period.
void print_check_offline(PrintManager *m, Ts now) {
    Arena *a = arena_new();
    StrList devices = {};
    lock(&m->view);
    list_for(DevRun *, run, &m->runs) list_push(a, &devices, (*run)->id);
    unlock(&m->view);
    list_for(Str, id, &devices) {
        Str note = pm_offline_note(m, a, *id, now);
        if (!str_is_some(note)) continue;
        lock(&m->view);
        DevRun *run = pm_run_find(m, *id);
        bool first = run && !run->offline_warned;
        if (first) run->offline_warned = true;
        unlock(&m->view);
        if (first) log_warn("device %.*s: %.*s", STR_ARG(*id), STR_ARG(note));
    }
    arena_free(a);
}

// ---- the watchers ---------------------------------------------------------------------------------------------------

struct Watch {
    PrintManager *m;
    Cancel *stop;
    Thread *supervisor, *queue;
};

typedef struct Child {
    Watch *watch;
    Printer *printer;
    Thread *thread;
    atomic_bool done; // the printer was unregistered
} Child;

static void poll_device(PrintManager *m, Printer *printer) {
    Arena *a = arena_new();
    DeviceStatus status = {};
    Err err = {};
    if (!printer_status(printer, a, &status, &err)) {
        status = status_offline(printer->info.id);
        status.message = device_error_text(a, &err);
    }
    print_observe_status(m, &status, now_ms());
    arena_free(a);
}

static void take_update(PrintManager *m, Printer *printer, Sub **sub, Cancel *stop) {
    Msg *msg = nullptr;
    uint64_t missed = 0;
    switch (sub_recv(*sub, 0, &msg, &missed)) {
    case SUB_OK:
        print_observe_status(m, msg_data(msg), now_ms());
        msg_unref(msg);
        break;
    case SUB_LAGGED: poll_device(m, printer); break;
    case SUB_CLOSED:
        // The driver dropped its feed; keep polling until the printer is unregistered.
        cancel_wait(stop, m->config.poll_interval);
        sub_free(*sub);
        *sub = topic_subscribe(printer->updates);
        break;
    case SUB_TIMEOUT: break;
    }
}

// One printer: listen to its live updates and poll it, until it is unregistered.
static void watch_device(void *arg) {
    Child *child = arg;
    PrintManager *m = child->watch->m;
    Cancel *stop = child->watch->stop;
    Printer *printer = child->printer;
    Sub *sub = printer->updates ? topic_subscribe(printer->updates) : nullptr;
    int64_t interval = MAX(m->config.poll_interval, 1);
    int64_t next = mono_ms();
    while (!cancel_fired(stop)) {
        int64_t now = mono_ms();
        if (now >= next) {
            Printer *registered = devices_get(m->devices, printer->info.id);
            if (!registered) break;
            printer_unref(registered);
            poll_device(m, printer);
            print_check_offline(m, now_ms());
            next = MAX(next + interval, mono_ms());
            continue;
        }
        struct pollfd fds[2] = {{.fd = cancel_fd(stop), .events = POLLIN},
                                {.fd = sub ? sub_fd(sub) : -1, .events = POLLIN}};
        int ready = poll(fds, 2, (int)MIN(next - now, INT32_MAX));
        if (ready > 0 && sub && fds[1].revents && !cancel_fired(stop)) take_update(m, printer, &sub, stop);
    }
    sub_free(sub);
    atomic_store(&child->done, true);
}

typedef struct Children {
    Child **items;
    size_t len, cap;
} Children;

static void end_child(Children *children, size_t at) {
    Child *child = children->items[at];
    thread_join(child->thread);
    printer_unref(child->printer);
    free(child);
    list_remove(children, at);
}

static bool is_watched(const Children *children, Str device_id) {
    for (size_t i = 0; i < children->len; i++)
        if (str_eq(children->items[i]->printer->info.id, device_id)) return true;
    return false;
}

// Watches every registered printer, and any that is registered later.
static void supervise(void *arg) {
    Watch *watch = arg;
    Arena *a = arena_new(); // the list of children
    Arena *round = arena_new();
    Children children = {};
    while (!cancel_fired(watch->stop)) {
        for (size_t i = children.len; i-- > 0;)
            if (atomic_load(&children.items[i]->done)) end_child(&children, i);
        PrinterRefs printers = {};
        devices_list(watch->m->devices, round, &printers);
        for (size_t i = 0; i < printers.len; i++) {
            if (is_watched(&children, printers.items[i]->info.id)) continue;
            Child *child = xmalloc(sizeof *child);
            child->watch = watch;
            child->printer = printer_ref(printers.items[i]);
            atomic_init(&child->done, false);
            child->thread = thread_start("print-watch", watch_device, child);
            list_push(a, &children, child);
        }
        printer_refs_free(&printers);
        arena_reset(round);
        cancel_wait(watch->stop, MAX(watch->m->config.rescan_interval, 1));
    }
    while (children.len) end_child(&children, children.len - 1);
    arena_free(round);
    arena_free(a);
}

// Its own thread: sending a file to a printer takes a while and must not hold up the watching.
static void run_queue(void *arg) {
    Watch *watch = arg;
    PrintManager *m = watch->m;
    int64_t interval = MAX(m->config.queue_interval, 1);
    int64_t next = mono_ms();
    while (!cancel_fired(watch->stop)) {
        pm_start_due(m, now_ms(), watch->stop);
        pm_stage_queue(m, watch->stop);
        next = MAX(next + interval, mono_ms());
        cancel_wait(watch->stop, next - mono_ms());
    }
}

void print_watch(PrintManager *m) {
    lock(&m->watch_lock);
    if (!m->watch && !pm_closing(m)) {
        Watch *watch = xmalloc(sizeof *watch);
        watch->m = m;
        watch->stop = cancel_new();
        watch->supervisor = thread_start("print-printers", supervise, watch);
        watch->queue = thread_start("print-queue", run_queue, watch);
        m->watch = watch;
    }
    unlock(&m->watch_lock);
}

void pm_stop_watching(PrintManager *m) {
    lock(&m->watch_lock);
    Watch *watch = m->watch;
    m->watch = nullptr;
    unlock(&m->watch_lock);
    if (!watch) return;
    cancel_fire(watch->stop);
    thread_join(watch->supervisor);
    thread_join(watch->queue);
    cancel_unref(watch->stop);
    free(watch);
}

void print_unwatch(PrintManager *m) { pm_stop_watching(m); }
