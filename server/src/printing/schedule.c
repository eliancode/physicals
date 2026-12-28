// The queue on its own: scheduled starts, and the files of queued requests put on the printers. Nothing here asks a
// printer to start; a due start goes through start.c.
#include "printing/internal.h"

#define JOB_SEEN_REASON "the printer started a job before the scheduled time, so the bed is no longer known to be clear"

bool print_check_schedule_time(Arena *a, Ts at, Ts now, Err *err) {
    if (at <= now) return fail(a, err, PRINT_REFUSED, "the scheduled time is in the past");
    int64_t ahead;
    if (__builtin_sub_overflow(at, now, &ahead)) ahead = INT64_MAX;
    if (ahead > MAX_SCHEDULE_AHEAD_MS)
        return fail(a, err, PRINT_REFUSED, "a start can be scheduled at most %lld h ahead",
                    MAX_SCHEDULE_AHEAD_MS / (60 * 60 * 1000));
    return true;
}

static bool schedule_locked(PrintManager *m, Arena *a, Str id, Str device_id, Ts at, bool level_bed, uint64_t uses,
                            Word said, ScheduledStart *out, Err *err) {
    if (!print_check_schedule_time(a, at, now_ms(), err)) return false;
    PrintRequest request = {};
    if (!print_get(m, a, id, &request, err)) return false;

    lock(&m->view);
    const DevRun *run = pm_run_find(m, device_id);
    bool ok = true;
    if ((run ? run->bed_uses : 0) != uses || state_active_on(&m->state, device_id))
        ok = fail(a, err, PRINT_REFUSED,
                  "a print is on the printer, so the bed is not clear; say it again when that print is off");
    else if (request.state != PRINT_QUEUED)
        ok = fail(a, err, PRINT_REFUSED, "print request %.*s is %s, not waiting in the queue", STR_ARG(id),
                  pm_state_word(request.state));
    else
        ok = pm_check_filament(&m->state, a, &request, err);
    unlock(&m->view);
    if (!ok) return false;

    ScheduledStart start = {.device_id = device_id, .request_id = str_dup(a, id), .at = at, .level_bed = level_bed};
    Event e = {.type = EVENT_PRINT_START_SCHEDULED, .print_start_scheduled = {start}};
    if (!pm_commit(m, a, (StreamId){STREAM_DEVICE, device_id}, &e, 1, err)) return false;
    lock(&m->view);
    DevRun *after = pm_run(m, device_id);
    after->scheduled_uses = uses; // the confirmation is about the bed as it was then
    said.ended = str_dup(m->state.a, said.ended);
    state_bed(&m->state, device_id)->scheduled = said;
    pm_set_blocked(after, nullptr);
    unlock(&m->view);
    *out = start;
    return true;
}

// A person confirms now; the print starts later, at most once.
bool print_schedule(PrintManager *m, Arena *a, Str id, Ts at, StartPrint said, ScheduledStart *out, Err *err) {
    if (!pm_confirmed(a, said, err)) return false;
    if (!m->config.queue_automation)
        return fail(a, err, PRINT_REFUSED, "scheduled starts are disabled in the server config");
    if (!print_check_schedule_time(a, at, now_ms(), err)) return false;
    PrintRequest request = {};
    if (!print_get(m, a, id, &request, err)) return false;
    Str device_id = request.device_id;
    Printer *printer = pm_printer(m, a, device_id, err);
    if (!printer) return false;
    // An unreachable printer is fine (it may be switched off until then); one with a job on it is not.
    uint64_t uses = print_bed_uses(m, device_id);
    DeviceStatus status = {};
    Err asked = {};
    bool answered = printer_status(printer, a, &status, &asked);
    printer_unref(printer);
    if (answered && pm_has_job(status.state)) {
        if (!pm_observe(m, a, &status, now_ms(), err)) return false;
        return fail(a, err, PRINT_REFUSED, "a print is on the printer, so the bed is not clear");
    }
    // The job the printer shows as ended is the one the person cleared off.
    Word word = {};
    if (answered) word = (Word){.ended = state_ended_job(a, &status), .seen_at = pm_reach_now(m)};
    lock(&m->cmd);
    bool ok = schedule_locked(m, a, id, device_id, at, said.level_bed, uses, word, out, err);
    unlock(&m->cmd);
    return ok;
}

bool pm_drop_schedule(PrintManager *m, Arena *a, Str device_id, Str reason, bool *had, ScheduledStart *out, Err *err) {
    ScheduledStart old = {};
    lock(&m->view);
    const ScheduledStart *current = state_scheduled(&m->state, device_id);
    if (current) type_copy(a, &T_SCHEDULED_START, &old, current);
    unlock(&m->view);
    if (had) *had = current != nullptr;
    if (!current) return true;
    log_info("request %.*s: scheduled start dropped: %.*s", STR_ARG(old.request_id), STR_ARG(reason));
    Event e = {.type = EVENT_PRINT_START_UNSCHEDULED,
               .print_start_unscheduled = {.device_id = old.device_id, .request_id = old.request_id, .reason = reason}};
    if (!pm_commit(m, a, (StreamId){STREAM_DEVICE, old.device_id}, &e, 1, err)) return false;
    lock(&m->view);
    DevRun *run = pm_run_find(m, device_id);
    if (run) pm_set_blocked(run, nullptr);
    unlock(&m->view);
    if (out) *out = old;
    return true;
}

bool print_unschedule(PrintManager *m, Arena *a, Str device_id, Str reason, bool *had, ScheduledStart *out, Err *err) {
    lock(&m->cmd);
    bool ok = pm_drop_schedule(m, a, device_id, reason, had, out, err);
    unlock(&m->cmd);
    return ok;
}

// Whether this exact schedule is still the printer's.
static bool is_current(PrintManager *m, const ScheduledStart *s) {
    lock(&m->view);
    const ScheduledStart *current = state_scheduled(&m->state, s->device_id);
    bool same = current && type_eq(&T_SCHEDULED_START, current, s);
    unlock(&m->view);
    return same;
}

// Takes a scheduled start off, if it is still the printer's. Failing to write that down is only logged: it is tried
// again at the next tick, and start.c refuses it meanwhile.
static void call_off(PrintManager *m, Arena *a, const ScheduledStart *s, Str why) {
    lock(&m->cmd);
    Err err = {};
    if (is_current(m, s) && !pm_drop_schedule(m, a, s->device_id, why, nullptr, nullptr, &err)) {
        Str text = print_error_text(a, &err);
        log_warn("request %.*s: dropping a scheduled start failed: %.*s", STR_ARG(s->request_id), STR_ARG(text));
    }
    unlock(&m->cmd);
}

static void try_due(PrintManager *m, Arena *a, const ScheduledStart *s, Ts now, Cancel *stop) {
    int64_t late;
    if (__builtin_sub_overflow(now, s->at, &late)) late = INT64_MAX;
    lock(&m->view);
    DevRun *run = pm_run(m, s->device_id);
    bool used = run->bed_uses != run->scheduled_uses;
    Str blocked = run->start_blocked ? str_dup(a, str_from(run->start_blocked)) : S("the server was not running then");
    unlock(&m->view);
    if (late > m->config.schedule_window) {
        call_off(m, a, s, str_fmt(a, "it could not start near its time: %.*s", STR_ARG(blocked)));
        return;
    }
    if (used) {
        call_off(m, a, s, S(JOB_SEEN_REASON));
        return;
    }
    if (pm_scheduled_spent(m, s->device_id)) {
        call_off(m, a, s, S(SPENT_SCHEDULED));
        return;
    }
    PrintRequest started = {};
    Err err = {};
    if (pm_start_scheduled(m, a, s, stop, &started, &err)) {
        lock(&m->view);
        pm_set_blocked(pm_run(m, s->device_id), nullptr);
        unlock(&m->view);
        log_info("request %.*s: scheduled print started", STR_ARG(started.id));
        return;
    }
    Str why = print_error_text(a, &err);
    log_warn("request %.*s: scheduled start did not happen yet: %.*s", STR_ARG(s->request_id), STR_ARG(why));
    // The try itself may have shown that the word is spent: no use trying again.
    if (pm_scheduled_spent(m, s->device_id)) {
        call_off(m, a, s, S(SPENT_SCHEDULED));
    } else if (is_current(m, s)) {
        lock(&m->view);
        pm_set_blocked(pm_run(m, s->device_id), str_c(a, why));
        unlock(&m->view);
    }
}

void pm_start_due(PrintManager *m, Ts now, Cancel *stop) {
    if (!m->config.queue_automation) return;
    Arena *a = arena_new();
    ScheduledStartList due = {};
    lock(&m->view);
    list_for(ScheduledStart, s, &m->state.scheduled) {
        if (s->at > now) continue;
        ScheduledStart copy = {};
        type_copy(a, &T_SCHEDULED_START, &copy, s);
        list_push(a, &due, copy);
    }
    unlock(&m->view);
    list_for(ScheduledStart, s, &due) {
        if (cancel_fired(stop)) break;
        try_due(m, a, s, now, stop);
    }
    arena_free(a);
}

void print_start_due(PrintManager *m, Ts now) { pm_start_due(m, now, nullptr); }

// ---- files on the printers ------------------------------------------------------------------------------------------

typedef struct Waiting {
    Str id, file_name;
    BlobRef gcode;
} Waiting;
typedef LIST(Waiting) WaitingList;

// The queued requests of a free printer whose files are not on it yet.
static void not_on_printer(PrintManager *m, Arena *a, Str device_id, WaitingList *out) {
    lock(&m->view);
    int64_t now = mono_ms();
    if (!state_active_on(&m->state, device_id)) list_for(Str, id, &m->state.order) {
            const Rec *rec = state_request(&m->state, *id);
            if (!rec || !str_eq(rec->r.device_id, device_id) || rec->staged) continue;
            if (rec->retry_wait && rec->retry_at > now) continue;
            Waiting w = {.id = str_dup(a, rec->r.id), .file_name = printer_file(a, &rec->r)};
            type_copy(a, &T_BLOB_REF, &w.gcode, &rec->r.gcode);
            list_push(a, out, w);
        }
    unlock(&m->view);
}

static bool send_waiting(PrintManager *m, Arena *a, Printer *printer, const Waiting *w, Cancel *stop, Err *err) {
    Str device_id = printer->info.id;
    Str data;
    if (!pm_fetch_verified(m, a, &w->gcode, &data, err)) return false;
    // The list predates the previous uploads and the file read.
    lock(&m->view);
    const Rec *rec = state_request(&m->state, w->id);
    bool skip = state_active_on(&m->state, device_id) || !rec || rec->r.state != PRINT_QUEUED || rec->staged;
    unlock(&m->view);
    if (skip) return true;
    Err device = {};
    if (!printer_upload(printer, a, w->file_name, data, stop, &device)) return pm_device_error(a, err, &device);
    lock(&m->view);
    Rec *sent = state_request(&m->state, w->id);
    if (sent) sent->staged = true;
    unlock(&m->view);
    return true;
}

// One file. False: leave this printer alone until the next round.
static bool stage_one(PrintManager *m, Printer *printer, const Waiting *w, Cancel *stop) {
    Str device_id = printer->info.id;
    if (!pm_slot_acquire(m, device_id, stop)) return false;
    Arena *a = arena_new();
    lock(&m->view);
    bool busy = state_active_on(&m->state, device_id) != nullptr;
    unlock(&m->view);
    Err err = {};
    bool go_on = !busy && pm_check_ready(m, a, printer, device_id, nullptr, &err);
    if (go_on && !send_waiting(m, a, printer, w, stop, &err) && !cancel_fired(stop)) {
        Str why = print_error_text(a, &err);
        log_warn("request %.*s: putting the queued file on the printer failed: %.*s", STR_ARG(w->id), STR_ARG(why));
        lock(&m->view);
        Rec *rec = state_request(&m->state, w->id);
        if (rec) {
            rec->retry_wait = true;
            rec->retry_at = mono_ms() + m->config.stage_retry;
        }
        unlock(&m->view);
    }
    pm_slot_release(m, device_id);
    arena_free(a);
    return go_on;
}

void pm_stage_queue(PrintManager *m, Cancel *stop) {
    if (!m->config.queue_automation) return;
    Arena *a = arena_new();
    PrinterRefs printers = {};
    devices_list(m->devices, a, &printers);
    for (size_t i = 0; i < printers.len && !cancel_fired(stop); i++) {
        Printer *printer = printers.items[i];
        WaitingList waiting = {};
        not_on_printer(m, a, printer->info.id, &waiting);
        list_for(Waiting, w, &waiting) if (!stage_one(m, printer, w, stop)) break;
    }
    printer_refs_free(&printers);
    arena_free(a);
}

void print_stage_queue(PrintManager *m) { pm_stage_queue(m, nullptr); }
