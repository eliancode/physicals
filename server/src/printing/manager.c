// Opening and closing the manager, and the small things every command uses: the log, the printers, the blobs.
#include "printing/internal.h"

#include <time.h>

#define REPLAY_PAGE 1000

PrintConfig print_config_default(void) {
    return (PrintConfig){
        .offline_grace = 120 * 1000,
        .start_grace = 90 * 1000,
        .done_progress = 0.98F,
        .poll_interval = 10 * 1000,
        .rescan_interval = 15 * 1000,
        .queue_automation = true,
        .queue_interval = 5 * 1000,
        .schedule_window = 15 * 60 * 1000,
        .stage_retry = 60 * 1000,
        .send_timeout = 3 * 60 * 1000,
    };
}

// Not CLOCK_MONOTONIC: a suspended computer sees nothing of its printer either.
int64_t pm_reach_now(const PrintManager *m) {
    if (m->config.reach_clock) return m->config.reach_clock(m->config.reach_clock_ctx);
    struct timespec t;
    clock_gettime(CLOCK_BOOTTIME, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

Str print_error_text(Arena *a, const Err *err) {
    switch ((PrintErr)err->kind) {
    case PRINT_NOT_FOUND: return str_fmt(a, "not found: %.*s", STR_ARG(err->msg));
    case PRINT_REFUSED: return str_fmt(a, "refused: %.*s", STR_ARG(err->msg));
    case PRINT_OTHER: break;
    }
    return str_dup(a, err->msg);
}

bool pm_store_error(Arena *a, Err *err, const Err *store) {
    Str msg = store->msg;
    if (store->kind == STORE_NOT_FOUND) {
        if (str_starts(msg, S("not found: "))) msg = str_from_pos(msg, sizeof("not found: ") - 1);
        return fail(a, err, PRINT_NOT_FOUND, "%.*s", STR_ARG(msg));
    }
    return fail(a, err, PRINT_OTHER, "%.*s", STR_ARG(msg));
}

bool pm_device_error(Arena *a, Err *err, const Err *device) {
    if (device->kind == DEVICE_REFUSED)
        return fail(a, err, PRINT_REFUSED, "the printer refused: %.*s", STR_ARG(device->msg));
    Str text = device_error_text(a, device);
    return fail(a, err, PRINT_OTHER, "%.*s", STR_ARG(text));
}

Printer *pm_printer(PrintManager *m, Arena *a, Str device_id, Err *err) {
    Printer *printer = devices_get(m->devices, device_id);
    if (!printer) fail(a, err, PRINT_NOT_FOUND, "device %.*s", STR_ARG(device_id));
    return printer;
}

bool pm_commit(PrintManager *m, Arena *a, StreamId stream, const Event *events, size_t count, Err *err) {
    Arena *tmp = arena_new();
    StoredEventList rows = {};
    Err store = {};
    if (!events_append(tmp, m->events, stream, events, count, &rows, &store)) {
        pm_store_error(a, err, &store);
        arena_free(tmp);
        return false;
    }
    lock(&m->view);
    list_for(StoredEvent, row, &rows) state_apply(&m->state, row);
    unlock(&m->view);
    arena_free(tmp);
    return true;
}

bool pm_check_move(PrintManager *m, Arena *a, Str id, PrintState to, PrintRequest *out, Err *err) {
    lock(&m->view);
    const Rec *rec = state_request(&m->state, id);
    bool ok = true;
    if (!rec)
        ok = fail(a, err, PRINT_NOT_FOUND, "print request %.*s", STR_ARG(id));
    else if (!print_state_can_become(rec->r.state, to))
        ok = fail(a, err, PRINT_REFUSED, "print request %.*s is %s and cannot become %s", STR_ARG(id),
                  pm_state_word(rec->r.state), pm_state_word(to));
    else if (out)
        type_copy(a, &T_PRINT_REQUEST, out, &rec->r);
    unlock(&m->view);
    return ok;
}

bool pm_move(PrintManager *m, Arena *a, Str id, PrintState to, Str reason, Actor by, Err *err) {
    if (!pm_check_move(m, a, id, to, nullptr, err)) return false;
    Event e = {.type = EVENT_PRINT_REQUEST_MOVED,
               .print_request_moved = {.request_id = id, .to = to, .reason = reason, .by = by}};
    return pm_commit(m, a, (StreamId){STREAM_PRINT_REQUEST, id}, &e, 1, err);
}

bool pm_read_blob(PrintManager *m, Arena *a, Str sha256, Str *out, Err *err) {
    Err store = {};
    bool ok = m->config.read_blob ? m->config.read_blob(m->config.read_blob_ctx, a, m->blobs, sha256, out, &store)
                                  : blob_get(a, m->blobs, sha256, out, &store);
    return ok || pm_store_error(a, err, &store);
}

bool pm_fetch_verified(PrintManager *m, Arena *a, const BlobRef *blob, Str *out, Err *err) {
    Str data;
    if (!pm_read_blob(m, a, blob->sha256, &data, err)) return false;
    if (!str_eq_nocase(sha256_hex(a, data), blob->sha256))
        return fail(a, err, PRINT_REFUSED, "the stored file %.*s does not match its SHA-256; it was changed or damaged",
                    STR_ARG(blob->sha256));
    if (data.len != blob->size)
        return fail(a, err, PRINT_REFUSED, "the stored file %.*s is %zu bytes, not the %llu it was filed with",
                    STR_ARG(blob->sha256), data.len, (unsigned long long)blob->size);
    *out = data;
    return true;
}

DevRun *pm_run_find(PrintManager *m, Str device_id) {
    list_for(DevRun *, run, &m->runs) if (str_eq((*run)->id, device_id)) return *run;
    return nullptr;
}

DevRun *pm_run(PrintManager *m, Str device_id) {
    DevRun *run = pm_run_find(m, device_id);
    if (run) return run;
    run = NEW(m->run_arena, DevRun);
    run->id = str_dup(m->run_arena, device_id);
    list_push(m->run_arena, &m->runs, run);
    return run;
}

void pm_set_blocked(DevRun *run, const char *why) {
    free(run->start_blocked);
    run->start_blocked = nullptr;
    if (!why) return;
    size_t n = strlen(why) + 1;
    run->start_blocked = xmalloc(n);
    memcpy(run->start_blocked, why, n);
}

void pm_use_bed(PrintManager *m, Str device_id) {
    lock(&m->view);
    pm_run(m, device_id)->bed_uses++;
    unlock(&m->view);
}

uint64_t print_bed_uses(PrintManager *m, Str device_id) {
    lock(&m->view);
    const DevRun *run = pm_run_find(m, device_id);
    uint64_t uses = run ? run->bed_uses : 0;
    unlock(&m->view);
    return uses;
}

void pm_reset_run(PrintManager *m, Str device_id) {
    lock(&m->view);
    DevRun *run = pm_run(m, device_id);
    run->last_progress = (OptF32){};
    run->reach = (PrintReach){};
    run->saw_active = false;
    unlock(&m->view);
}

const char *pm_state_word(PrintState s) {
    static const char *const words[] = {
        [PRINT_DRAFTED] = "Drafted",   [PRINT_QUEUED] = "Queued",       [PRINT_ARMED] = "Armed",
        [PRINT_RUNNING] = "Running",   [PRINT_DONE] = "Done",           [PRINT_FAILED] = "Failed",
        [PRINT_DECLINED] = "Declined", [PRINT_CANCELLED] = "Cancelled", [PRINT_EXPIRED] = "Expired",
    };
    return (size_t)s < COUNT_OF(words) ? words[s] : "?";
}

const char *pm_printer_word(PrinterState s) {
    static const char *const words[] = {
        [PRINTER_OFFLINE] = "Offline",   [PRINTER_IDLE] = "Idle",     [PRINTER_PREPARING] = "Preparing",
        [PRINTER_PRINTING] = "Printing", [PRINTER_PAUSED] = "Paused", [PRINTER_FINISHED] = "Finished",
        [PRINTER_ERROR] = "Error",       [PRINTER_BUSY] = "Busy",
    };
    return (size_t)s < COUNT_OF(words) ? words[s] : "?";
}

bool pm_has_job(PrinterState s) { return s == PRINTER_PREPARING || s == PRINTER_PRINTING || s == PRINTER_PAUSED; }

bool pm_closing(PrintManager *m) {
    lock(&m->busy_lock);
    bool closing = m->closing;
    unlock(&m->busy_lock);
    return closing;
}

void pm_busy_add(PrintManager *m) {
    lock(&m->busy_lock);
    m->busy++;
    unlock(&m->busy_lock);
}

void pm_busy_done(PrintManager *m) {
    lock(&m->busy_lock);
    m->busy--;
    cond_wake(&m->idle);
    unlock(&m->busy_lock);
}

static void destroy(PrintManager *m) {
    list_for(DevRun *, run, &m->runs) free((*run)->start_blocked);
    state_free(&m->state);
    arena_free(m->run_arena);
    arena_free(m->slot_arena);
    pthread_mutex_destroy(&m->cmd);
    pthread_mutex_destroy(&m->view);
    pthread_mutex_destroy(&m->slot_lock);
    pthread_mutex_destroy(&m->busy_lock);
    pthread_mutex_destroy(&m->watch_lock);
    pthread_cond_destroy(&m->slot_free);
    pthread_cond_destroy(&m->idle);
    free(m);
}

static bool replay(PrintManager *m, Arena *a, Err *err) {
    Arena *page = arena_new();
    bool ok = true;
    while (ok) {
        int64_t before = m->state.applied_seq;
        StoredEventList rows = {};
        Err store = {};
        if (!events_read_all(page, m->events, before, REPLAY_PAGE, &rows, &store)) {
            ok = pm_store_error(a, err, &store);
            break;
        }
        list_for(StoredEvent, row, &rows) state_apply(&m->state, row);
        bool more = rows.len > 0 && m->state.applied_seq != before;
        arena_reset(page);
        if (!more) break;
    }
    arena_free(page);
    return ok;
}

// Drop schedules if automation was turned off. A request also cannot stay armed across a restart: the process that was
// sending it is gone, and nobody knows whether the printer got the file. Fail it, so a person looks at the printer.
static bool settle_interrupted(PrintManager *m, Arena *a, Err *err) {
    Arena *tmp = arena_new();
    bool ok = true;
    lock(&m->cmd);
    if (!m->config.queue_automation) {
        StrList devices = {};
        lock(&m->view);
        list_for(ScheduledStart, s, &m->state.scheduled) list_push(tmp, &devices, str_dup(tmp, s->device_id));
        unlock(&m->view);
        list_for(Str, device, &devices) {
            ok = pm_drop_schedule(m, a, *device, S("scheduled starts are disabled in the server config"), nullptr,
                                  nullptr, err);
            if (!ok) break;
        }
    }
    StrList armed = {};
    lock(&m->view);
    list_for(Rec *, rec, &m->state.requests) if ((*rec)->r.state == PRINT_ARMED)
        list_push(tmp, &armed, str_dup(tmp, (*rec)->r.id));
    unlock(&m->view);
    for (size_t i = 0; ok && i < armed.len; i++) {
        log_warn("request %.*s was armed when the server stopped; failing it", STR_ARG(armed.items[i]));
        ok = pm_move(m, a, armed.items[i], PRINT_FAILED,
                     S("the server stopped while the job was being sent to the printer; check the printer, then file "
                       "the request again"),
                     ACTOR_SYSTEM, err);
    }
    unlock(&m->cmd);
    arena_free(tmp);
    return ok;
}

PrintManager *print_open(Arena *a, EventStore *events, BlobStore *blobs, Devices *devices, const PrintConfig *config,
                         Err *err) {
    PrintManager *m = xmalloc(sizeof *m);
    m->events = events;
    m->blobs = blobs;
    m->devices = devices;
    m->config = config ? *config : print_config_default();
    m->run_arena = arena_new();
    m->slot_arena = arena_new();
    state_init(&m->state);
    mutex_init(&m->cmd);
    mutex_init(&m->view);
    mutex_init(&m->slot_lock);
    mutex_init(&m->busy_lock);
    mutex_init(&m->watch_lock);
    cond_init(&m->slot_free);
    cond_init(&m->idle);
    if (!replay(m, a, err) || !settle_interrupted(m, a, err)) {
        destroy(m);
        return nullptr;
    }
    return m;
}

void print_close(PrintManager *m) {
    if (!m) return;
    lock(&m->busy_lock);
    m->closing = true; // no new start from here on
    unlock(&m->busy_lock);
    pm_stop_watching(m);
    lock(&m->busy_lock);
    while (m->busy > 0) cond_wait_ms(&m->idle, &m->busy_lock, -1);
    unlock(&m->busy_lock);
    destroy(m);
}
