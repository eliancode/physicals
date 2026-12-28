// Starting a print. This is the only file that asks a printer to start.
//
// Who can get here, and on whose word:
//   print_start_next, print_start_request: the StartPrint a person gave with this call.
//   pm_start_scheduled: the confirmation a person gave to print_schedule, logged as print_start_scheduled.
//
// The way to printer_start: run_start (refuses without both confirmations) -> arm (binds the confirmation to one
// request, under `cmd`, and uses it up) -> send_file -> finish (is it still ours?) -> send_start.
#include "printing/internal.h"

bool pm_confirmed(Arena *a, StartPrint said, Err *err) {
    if (said.bed_clear && said.filament_loaded) return true;
    return fail(a, err, PRINT_REFUSED,
                "a person must confirm the bed is clear and the filament is loaded before a print starts");
}

bool pm_check_balance(Arena *a, const Spool *spool, float grams, Err *err) {
    if (spool_has_enough(spool, grams)) return true;
    return fail(a, err, PRINT_REFUSED, "spool %.*s has %.0f g left; the print needs %.0f g plus a 10 g margin",
                STR_ARG(spool->id), (double)spool->remaining_g, (double)grams);
}

// The spool recorded in the printer must suit the request.
bool pm_check_filament(const State *st, Arena *a, const PrintRequest *next, Err *err) {
    if (str_is_some(next->spool_id)) {
        const Spool *spool = state_spool(st, next->spool_id);
        if (!spool)
            return fail(a, err, PRINT_REFUSED, "request %.*s expects spool %.*s, which was removed", STR_ARG(next->id),
                        STR_ARG(next->spool_id));
        if (!str_is_some(spool->loaded_in) || !str_eq(spool->loaded_in, next->device_id))
            return fail(a, err, PRINT_REFUSED,
                        "request %.*s expects the %.*s %.*s spool (%.*s) in this printer; record it with load_spool "
                        "first",
                        STR_ARG(next->id), STR_ARG(spool->color), STR_ARG(spool->material), STR_ARG(next->spool_id));
        return pm_check_balance(a, spool, next->summary.weight_g, err);
    }
    const Spool *loaded = state_spool_in(st, next->device_id);
    if (loaded && !str_eq_nocase(loaded->material, next->summary.material))
        return fail(a, err, PRINT_REFUSED, "request %.*s is %.*s but the spool recorded in this printer is %.*s",
                    STR_ARG(next->id), STR_ARG(next->summary.material), STR_ARG(loaded->material));
    return true;
}

bool pm_check_ready(PrintManager *m, Arena *a, Printer *printer, Str device_id, DeviceStatus *seen, Err *err) {
    DeviceStatus status = {};
    Err device = {};
    bool answered = printer_status(printer, a, &status, &device);
    pm_saw(m, device_id, answered ? &status : nullptr);
    if (!answered) return pm_device_error(a, err, &device);
    if (seen) *seen = status;
    if (status_accepts_job(&status)) return true;
    // A job observed between watcher ticks also invalidates the previous clear-bed confirmation.
    if (pm_has_job(status.state) && !pm_observe(m, a, &status, now_ms(), err)) return false;
    return fail(a, err, PRINT_REFUSED, "the printer is %s and cannot take a job now", pm_printer_word(status.state));
}

bool pm_back_to_queue(PrintManager *m, Arena *a, Str id, Str why, Err *err) {
    lock(&m->view);
    Rec *rec = state_request(&m->state, id);
    if (rec) {
        rec->retry_wait = true;
        rec->retry_at = mono_ms() + m->config.stage_retry;
    }
    unlock(&m->view);
    return pm_move(m, a, id, PRINT_QUEUED, why, ACTOR_SYSTEM, err);
}

// ---- one upload at a time per printer -------------------------------------------------------------------------------

static Slot *slot_of(PrintManager *m, Str device_id) {
    list_for(Slot *, slot, &m->slots) if (str_eq((*slot)->device_id, device_id)) return *slot;
    Slot *slot = NEW(m->slot_arena, Slot);
    slot->device_id = str_dup(m->slot_arena, device_id);
    list_push(m->slot_arena, &m->slots, slot);
    return slot;
}

bool pm_slot_acquire(PrintManager *m, Str device_id, Cancel *cancel) {
    lock(&m->slot_lock);
    Slot *slot = slot_of(m, device_id);
    while (slot->busy && !cancel_fired(cancel)) cond_wait_ms(&m->slot_free, &m->slot_lock, cancel ? 10 : -1);
    bool ours = !cancel_fired(cancel);
    if (ours) slot->busy = true;
    unlock(&m->slot_lock);
    return ours;
}

void pm_slot_release(PrintManager *m, Str device_id) {
    lock(&m->slot_lock);
    slot_of(m, device_id)->busy = false;
    cond_wake(&m->slot_free);
    unlock(&m->slot_lock);
}

// ---- sending the file, with a time limit ----------------------------------------------------------------------------

// Shared by the start that waits and the thread that sends; the last one frees it.
typedef struct Upload {
    Mutex lock;
    Cond changed;
    int refs;
    bool done, ok;
    Err err;
    PrintManager *m;
    Printer *printer;
    Arena *arena; // owns the strings and the file
    Str device_id, file_name, data;
    Cancel *cancel;
} Upload;

static void upload_unref(Upload *u) {
    lock(&u->lock);
    bool last = --u->refs == 0;
    unlock(&u->lock);
    if (!last) return;
    printer_unref(u->printer);
    cancel_unref(u->cancel);
    arena_free(u->arena);
    pthread_mutex_destroy(&u->lock);
    pthread_cond_destroy(&u->changed);
    free(u);
}

static void upload_thread(void *arg) {
    Upload *u = arg;
    PrintManager *m = u->m;
    bool ok = false;
    Err err = {};
    if (pm_slot_acquire(m, u->device_id, u->cancel)) {
        ok = printer_upload(u->printer, u->arena, u->file_name, u->data, u->cancel, &err);
        pm_slot_release(m, u->device_id);
    }
    lock(&u->lock);
    u->done = true;
    u->ok = ok;
    u->err = err;
    cond_wake(&u->changed);
    unlock(&u->lock);
    upload_unref(u);
    pm_busy_done(m);
}

// A duration as Rust's Debug prints it: "50ms", "1.5s", "180s".
static Str duration_text(Arena *a, int64_t ms) {
    if (ms <= 0) return S("0ns");
    if (ms < 1000) return str_fmt(a, "%lldms", (long long)ms);
    int fraction = (int)(ms % 1000), digits = 3;
    if (!fraction) return str_fmt(a, "%llds", (long long)(ms / 1000));
    while (fraction % 10 == 0) {
        fraction /= 10;
        digits--;
    }
    return str_fmt(a, "%lld.%0*ds", (long long)(ms / 1000), digits, fraction);
}

// Sends the file, waiting at most send_timeout. Takes over `data_arena`. STR_NONE when it arrived, else what went
// wrong. A driver that returns late is left to finish on its own, so it cannot hold up the request.
static Str send_file(PrintManager *m, Arena *a, Printer *printer, Str device_id, Str file_name, Arena *data_arena,
                     Str data) {
    Upload *u = xmalloc(sizeof *u);
    *u = (Upload){
        .refs = 2, .m = m, .printer = printer_ref(printer), .arena = data_arena, .data = data, .cancel = cancel_new()};
    u->device_id = str_dup(data_arena, device_id);
    u->file_name = str_dup(data_arena, file_name);
    mutex_init(&u->lock);
    cond_init(&u->changed);
    int64_t deadline = mono_ms() + m->config.send_timeout;
    pm_busy_add(m);
    thread_detach(thread_start("print-upload", upload_thread, u));

    Str problem = STR_NONE;
    lock(&u->lock);
    while (!u->done) {
        int64_t left = deadline - mono_ms();
        if (left <= 0) break;
        cond_wait_ms(&u->changed, &u->lock, left);
    }
    if (!u->done) {
        cancel_fire(u->cancel);
        Str limit = duration_text(a, m->config.send_timeout);
        problem = str_fmt(a, "not done within %.*s", STR_ARG(limit));
    } else if (!u->ok) {
        problem = device_error_text(a, &u->err);
    }
    unlock(&u->lock);
    upload_unref(u);
    return problem;
}

// ---- the start ------------------------------------------------------------------------------------------------------

// One confirmed start. It runs in a thread of its own, so it ends properly when the caller goes away.
typedef struct Job {
    Mutex lock;
    Cond changed;
    int refs;
    bool done, ok;
    PrintManager *m;
    Arena *arena; // the arguments, the result and the error
    Str device_id;
    Str want; // STR_NONE: the next in the queue
    StartPrint said;
    bool scheduled;
    ScheduledStart schedule;
    PrintRequest result;
    Err err;
} Job;

// The request a start would take on this printer (`want`, or else the first in the queue), or null and why. One job at
// a time. Callers hold `view`.
static const Rec *next_up(const State *st, Arena *a, Str device_id, Str want, Err *err) {
    const Rec *active = state_active_on(st, device_id);
    if (active) {
        fail(a, err, PRINT_REFUSED, "print request %.*s is already %s on this printer; one job at a time",
             STR_ARG(active->r.id), pm_state_word(active->r.state));
        return nullptr;
    }
    if (!str_is_some(want)) {
        const Rec *first = state_first_queued(st, device_id, nullptr);
        if (!first) fail(a, err, PRINT_NOT_FOUND, "no print request waiting for device %.*s", STR_ARG(device_id));
        return first;
    }
    const Rec *wanted = state_request(st, want);
    if (!wanted) {
        fail(a, err, PRINT_NOT_FOUND, "print request %.*s", STR_ARG(want));
    } else if (wanted->r.state != PRINT_QUEUED) {
        fail(a, err, PRINT_REFUSED, "print request %.*s is %s, not waiting in the queue", STR_ARG(want),
             pm_state_word(wanted->r.state));
        return nullptr;
    }
    return wanted;
}

// next_up, with the filament checked too, copied out.
static bool pick(PrintManager *m, Arena *a, Str device_id, Str want, PrintRequest *out, Err *err) {
    lock(&m->view);
    const Rec *next = next_up(&m->state, a, device_id, want, err);
    bool ok = next && pm_check_filament(&m->state, a, &next->r, err);
    if (ok) type_copy(a, &T_PRINT_REQUEST, out, &next->r);
    unlock(&m->view);
    return ok;
}

// Nothing the confirmation was about may have changed while the file was read. Callers hold `cmd`.
static bool unchanged(Job *job, uint64_t uses, Err *err) {
    PrintManager *m = job->m;
    Arena *a = job->arena;
    lock(&m->view);
    const DevRun *run = pm_run_find(m, job->device_id);
    uint64_t now = run ? run->bed_uses : 0;
    uint64_t confirmed_at = run ? run->scheduled_uses : 0;
    const ScheduledStart *current = state_scheduled(&m->state, job->device_id);
    const Bed *bed = state_bed(&m->state, job->device_id);
    bool ok = true;
    if (job->scheduled && (!current || !type_eq(&T_SCHEDULED_START, current, &job->schedule)))
        ok = fail(a, err, PRINT_REFUSED, "the scheduled start was changed or called off before it could begin");
    else if (job->scheduled && (now != confirmed_at || bed->scheduled.spent))
        ok = fail(a, err, PRINT_REFUSED, SPENT_SCHEDULED);
    else if (now != uses || bed->sending.spent)
        ok = fail(a, err, PRINT_REFUSED, SPENT_PREPARING);
    unlock(&m->view);
    return ok;
}

// Uses up the confirmation: the request becomes armed. `turn` is the bed count that belongs to this start.
// Callers hold `cmd`.
static bool arm(Job *job, uint64_t uses, const PrintRequest *candidate, uint64_t *turn, Err *err) {
    PrintManager *m = job->m;
    Arena *a = job->arena;
    if (!unchanged(job, uses, err)) return false;
    PrintRequest again = {};
    if (!pick(m, a, job->device_id, job->want, &again, err)) return false;
    if (!str_eq(again.id, candidate->id) || !type_eq(&T_BLOB_REF, &again.gcode, &candidate->gcode))
        return fail(a, err, PRINT_REFUSED, "the queue changed while the print was being prepared; try again");
    if (!pm_move(m, a, candidate->id, PRINT_ARMED, STR_NONE, ACTOR_PERSON, err)) return false;
    // A start scheduled for another print counted on this clear bed.
    if (!pm_drop_schedule(m, a, job->device_id, S("another print was started on the printer"), nullptr, nullptr, err))
        return false;
    pm_use_bed(m, job->device_id);
    *turn = print_bed_uses(m, job->device_id);
    return true;
}

// While this one sends, the request may go back to the queue and be confirmed a second time. Each start acts only on
// its own confirmation.
static bool still_ours(Job *job, Str id, uint64_t turn) {
    PrintManager *m = job->m;
    lock(&m->view);
    const DevRun *run = pm_run_find(m, job->device_id);
    const Rec *active = state_active_on(&m->state, job->device_id);
    bool ours = run && run->bed_uses == turn && active && str_eq(active->r.id, id) && active->r.state == PRINT_ARMED;
    unlock(&m->view);
    return ours;
}

// THE START. It relies on the confirmation in job->said: a person's "the bed is clear and the filament is loaded",
// given with this call or to print_schedule, checked by run_start, bound to this request by arm and used by nothing
// since (finish: still_ours). Callers hold `cmd`.
static bool send_start(Job *job, Printer *printer, const PrintRequest *request, Str file_name, Err *err) {
    PrintManager *m = job->m;
    Arena *a = job->arena;
    StartOptions options = {.level_bed = job->said.level_bed, .time_lapse = request->time_lapse};
    Err answer = {};
    if (!printer_start(printer, a, file_name, options, &answer)) {
        Err as_print = {};
        pm_device_error(a, &as_print, &answer);
        Str why = print_error_text(a, &as_print);
        Str msg = str_fmt(a, "the printer did not start the job: %.*s", STR_ARG(why));
        // Without an answer the job may be running, so do not offer to start it a second time.
        bool logged = answer.kind == DEVICE_REFUSED ? pm_back_to_queue(m, a, request->id, msg, err)
                                                    : pm_move(m, a, request->id, PRINT_FAILED, msg, ACTOR_SYSTEM, err);
        return logged && fail(a, err, PRINT_OTHER, "%.*s", STR_ARG(msg));
    }
    if (!pm_move(m, a, request->id, PRINT_RUNNING, STR_NONE, ACTOR_SYSTEM, err)) return false;
    pm_reset_run(m, job->device_id);
    return print_get(m, a, request->id, &job->result, err);
}

// The file is on the printer. Callers hold `cmd`.
static bool finish(Job *job, Printer *printer, const PrintRequest *request, Str file_name, uint64_t turn,
                   const Err *not_ready) {
    PrintManager *m = job->m;
    Arena *a = job->arena;
    Err *err = &job->err;
    PrintRequest current = {};
    if (!print_get(m, a, request->id, &current, err)) return false;
    if (!still_ours(job, request->id, turn))
        return fail(a, err, PRINT_REFUSED, "print request %.*s became %s while it was being sent; nothing was started",
                    STR_ARG(request->id), pm_state_word(current.state));
    if (not_ready) {
        Str why = print_error_text(a, not_ready);
        Str msg = str_fmt(a, "the printer could not take the job: %.*s", STR_ARG(why));
        return pm_back_to_queue(m, a, request->id, msg, err) && fail(a, err, PRINT_OTHER, "%.*s", STR_ARG(msg));
    }
    // A job that ran and ended while the file was on its way leaves a printer that looks ready.
    lock(&m->view);
    bool spent = state_bed(&m->state, job->device_id)->sending.spent;
    unlock(&m->view);
    if (spent) {
        const char *why = job->scheduled ? SPENT_SCHEDULED : SPENT_PREPARING;
        return pm_back_to_queue(m, a, request->id, str_from(why), err) && fail(a, err, PRINT_REFUSED, "%s", why);
    }
    return send_start(job, printer, request, file_name, err);
}

static bool start_on(Job *job, Printer *printer) {
    PrintManager *m = job->m;
    Arena *a = job->arena;
    Err *err = &job->err;
    uint64_t uses = print_bed_uses(m, job->device_id);
    DeviceStatus shown = {};
    if (!pm_check_ready(m, a, printer, job->device_id, &shown, err)) return false;
    // From here the confirmation is held against everything the printer shows. A scheduled one already is.
    int64_t seen_at = pm_reach_now(m);
    lock(&m->view);
    state_bed(&m->state, job->device_id)->sending =
        (Word){.ended = state_ended_job(m->state.a, &shown), .seen_at = seen_at};
    unlock(&m->view);

    PrintRequest request = {};
    if (!pick(m, a, job->device_id, job->want, &request, err)) return false;
    // What prints is exactly what was filed: read the file again and compare its hash.
    Arena *data_arena = arena_new();
    Str data;
    bool ok = pm_fetch_verified(m, data_arena, &request.gcode, &data, err);
    if (!ok) err->msg = str_dup(a, err->msg);

    uint64_t turn = 0;
    if (ok) {
        lock(&m->cmd);
        ok = arm(job, uses, &request, &turn, err);
        unlock(&m->cmd);
    }
    if (!ok) {
        arena_free(data_arena);
        return false;
    }

    Str file_name = printer_file(a, &request);
    Str problem = send_file(m, a, printer, job->device_id, file_name, data_arena, data);
    if (str_is_some(problem)) {
        Str msg = str_fmt(a, "sending the file to the printer failed: %.*s", STR_ARG(problem));
        lock(&m->cmd);
        ok = !still_ours(job, request.id, turn) || pm_back_to_queue(m, a, request.id, msg, err);
        unlock(&m->cmd);
        return ok && fail(a, err, PRINT_OTHER, "%.*s", STR_ARG(msg));
    }
    lock(&m->view);
    Rec *rec = state_request(&m->state, request.id);
    if (rec) rec->staged = true;
    unlock(&m->view);

    // Uploads can take minutes. The printer may have taken another job in the meantime.
    Err not_ready = {};
    bool ready = pm_check_ready(m, a, printer, job->device_id, nullptr, &not_ready);
    lock(&m->cmd);
    ok = finish(job, printer, &request, file_name, turn, ready ? nullptr : &not_ready);
    unlock(&m->cmd);
    return ok;
}

static bool run_start(Job *job) {
    // First of all: without both confirmations nothing else happens.
    if (!pm_confirmed(job->arena, job->said, &job->err)) return false;
    Printer *printer = pm_printer(job->m, job->arena, job->device_id, &job->err);
    if (!printer) return false;
    bool ok = start_on(job, printer);
    printer_unref(printer);
    return ok;
}

static void job_unref(Job *job) {
    lock(&job->lock);
    bool last = --job->refs == 0;
    unlock(&job->lock);
    if (!last) return;
    arena_free(job->arena);
    pthread_mutex_destroy(&job->lock);
    pthread_cond_destroy(&job->changed);
    free(job);
}

static void job_thread(void *arg) {
    Job *job = arg;
    PrintManager *m = job->m;
    bool ok = run_start(job);
    // Logged here: the caller may be gone. pm_start_due logs its own.
    if (!ok && !job->scheduled) {
        Str why = print_error_text(job->arena, &job->err);
        log_warn("device %.*s: a print did not start: %.*s", STR_ARG(job->device_id), STR_ARG(why));
    }
    lock(&job->lock);
    job->done = true;
    job->ok = ok;
    cond_wake(&job->changed);
    unlock(&job->lock);
    job_unref(job);
    pm_busy_done(m);
}

static bool start(PrintManager *m, Arena *a, Str device_id, Str want, StartPrint said, const ScheduledStart *schedule,
                  Cancel *stop, PrintRequest *out, Err *err) {
    lock(&m->busy_lock);
    bool closing = m->closing;
    if (!closing) m->busy++;
    unlock(&m->busy_lock);
    if (closing) return fail(a, err, PRINT_OTHER, "the server is shutting down");

    Job *job = xmalloc(sizeof *job);
    *job = (Job){.refs = 2, .m = m, .arena = arena_new(), .said = said};
    mutex_init(&job->lock);
    cond_init(&job->changed);
    job->device_id = str_dup(job->arena, device_id);
    job->want = str_dup(job->arena, want);
    if (schedule) {
        job->scheduled = true;
        type_copy(job->arena, &T_SCHEDULED_START, &job->schedule, schedule);
    }
    thread_detach(thread_start("print-start", job_thread, job));

    lock(&job->lock);
    while (!job->done && !cancel_fired(stop)) cond_wait_ms(&job->changed, &job->lock, stop ? 20 : -1);
    bool ok = false;
    if (!job->done) {
        fail(a, err, PRINT_OTHER, "the server is shutting down");
    } else if (job->ok) {
        ok = true;
        type_copy(a, &T_PRINT_REQUEST, out, &job->result);
    } else if (err) {
        *err = (Err){.kind = job->err.kind, .msg = str_dup(a, job->err.msg)};
    }
    unlock(&job->lock);
    job_unref(job);
    return ok;
}

// A person starts the next queued request: `said` is their word, given now.
bool print_start_next(PrintManager *m, Arena *a, Str device_id, StartPrint said, PrintRequest *out, Err *err) {
    return start(m, a, device_id, STR_NONE, said, nullptr, nullptr, out, err);
}

// A person starts this request: `said` is their word, given now.
bool print_start_request(PrintManager *m, Arena *a, Str id, StartPrint said, PrintRequest *out, Err *err) {
    PrintRequest request = {};
    if (!print_get(m, a, id, &request, err)) return false;
    return start(m, a, request.device_id, id, said, nullptr, nullptr, out, err);
}

// The word is the one a person gave to print_schedule, which refuses without both confirmations and is the only writer
// of print_start_scheduled. arm checks that this schedule is still the logged one and the bed unused since.
bool pm_start_scheduled(PrintManager *m, Arena *a, const ScheduledStart *schedule, Cancel *stop, PrintRequest *out,
                        Err *err) {
    StartPrint said = {.bed_clear = true, .filament_loaded = true, .level_bed = schedule->level_bed};
    return start(m, a, schedule->device_id, schedule->request_id, said, schedule, stop, out, err);
}
