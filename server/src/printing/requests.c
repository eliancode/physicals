// What can be done with requests without starting one: file, read, reorder, take out, cancel.
#include "printing/internal.h"

#include <math.h>

static void copy_request(Arena *a, PrintRequest *out, const PrintRequest *r) { type_copy(a, &T_PRINT_REQUEST, out, r); }

bool print_get(PrintManager *m, Arena *a, Str id, PrintRequest *out, Err *err) {
    lock(&m->view);
    const Rec *rec = state_request(&m->state, id);
    if (rec) copy_request(a, out, &rec->r);
    unlock(&m->view);
    return rec ? true : fail(a, err, PRINT_NOT_FOUND, "print request %.*s", STR_ARG(id));
}

static void add_scheduled(Arena *a, ScheduledStartList *out, const ScheduledStart *s) {
    ScheduledStart copy = {};
    type_copy(a, &T_SCHEDULED_START, &copy, s);
    list_push(a, out, copy);
}

void print_queue(PrintManager *m, Arena *a, QueueView *out) {
    *out = (QueueView){};
    lock(&m->view);
    list_for(Str, id, &m->state.order) {
        const Rec *rec = state_request(&m->state, *id);
        if (!rec) continue;
        PrintRequest copy = {};
        copy_request(a, &copy, &rec->r);
        list_push(a, &out->queue, copy);
        if (rec->staged) list_push(a, &out->on_printer, copy.id);
    }
    list_for(Rec *, rec, &m->state.requests) {
        if ((*rec)->r.state != PRINT_ARMED && (*rec)->r.state != PRINT_RUNNING) continue;
        PrintRequest copy = {};
        copy_request(a, &copy, &(*rec)->r);
        list_push(a, &out->active, copy);
    }
    list_for(ScheduledStart, s, &m->state.scheduled) add_scheduled(a, &out->scheduled, s);
    unlock(&m->view);
}

bool print_request_of_file(PrintManager *m, Arena *a, Str device_id, Str file, PrintRequest *out) {
    Arena *tmp = arena_new();
    const Rec *found = nullptr;
    lock(&m->view);
    list_for(Rec *, rec, &m->state.requests) {
        const PrintRequest *r = &(*rec)->r;
        // The newest if old names repeat.
        if (str_eq(r->device_id, device_id) && str_eq(printer_file(tmp, r), file) &&
            (!found || r->created >= found->r.created))
            found = *rec;
    }
    if (found) copy_request(a, out, &found->r);
    unlock(&m->view);
    arena_free(tmp);
    return found != nullptr;
}

static int newest_first(const void *left, const void *right) {
    const PrintRequest *l = left, *r = right;
    if (l->created != r->created) return l->created < r->created ? 1 : -1;
    return str_cmp(r->id, l->id);
}

void print_list(PrintManager *m, Arena *a, PrintRequestList *out) {
    *out = (PrintRequestList){};
    lock(&m->view);
    list_for(Rec *, rec, &m->state.requests) {
        PrintRequest copy = {};
        copy_request(a, &copy, &(*rec)->r);
        list_push(a, out, copy);
    }
    unlock(&m->view);
    if (out->len > 1) qsort(out->items, out->len, sizeof *out->items, newest_first);
}

uint32_t print_waiting(PrintManager *m) {
    uint32_t n = 0;
    lock(&m->view);
    list_for(Rec *, rec, &m->state.requests) if ((*rec)->r.state == PRINT_QUEUED) n++;
    unlock(&m->view);
    return n;
}

// The printer's status is offline during a run for longer than the grace period.
Str pm_offline_note(PrintManager *m, Arena *a, Str device_id, Ts now) {
    Str note = STR_NONE;
    lock(&m->view);
    const Rec *running = state_running_on(&m->state, device_id);
    const DevRun *run = pm_run_find(m, device_id);
    if (running && run && run->offline) {
        int64_t elapsed = now > run->offline_since ? now - run->offline_since : 0;
        if (elapsed >= m->config.offline_grace)
            note = str_fmt(a,
                           "the printer has been unreachable for %lld min during \"%.*s\"; the job is still shown as "
                           "running, check the printer",
                           (long long)(elapsed / 60000), STR_ARG(running->r.title));
    }
    unlock(&m->view);
    return note;
}

bool print_availability(PrintManager *m, Arena *a, Str device_id, DeviceAvailability *out, Err *err) {
    return print_availability_at(m, a, device_id, now_ms(), out, err);
}

bool print_availability_at(PrintManager *m, Arena *a, Str device_id, Ts now, DeviceAvailability *out, Err *err) {
    Printer *printer = pm_printer(m, a, device_id, err);
    if (!printer) return false;
    DeviceStatus status = {};
    Err device = {};
    // The printer is asked before anything is locked.
    bool ok = printer_status(printer, a, &status, &device);
    printer_unref(printer);
    if (!ok) return pm_device_error(a, err, &device);

    *out = (DeviceAvailability){.device_id = str_dup(a, device_id), .state = status.state};
    out->attention = pm_offline_note(m, a, device_id, now);
    lock(&m->view);
    const Rec *current = state_active_on(&m->state, device_id);
    const Rec *next = state_first_queued(&m->state, device_id, &out->queued);
    const Spool *spool = state_spool_in(&m->state, device_id);
    out->available = status_accepts_job(&status) && !current;
    if (current) {
        PrintRequest *copy = NEW(a, PrintRequest);
        copy_request(a, copy, &current->r);
        out->current = copy;
    }
    if (next) {
        PrintRequest *copy = NEW(a, PrintRequest);
        copy_request(a, copy, &next->r);
        out->next = copy;
    }
    if (spool) {
        Spool *copy = NEW(a, Spool);
        type_copy(a, &T_SPOOL, copy, spool);
        out->loaded_spool = copy;
    }
    unlock(&m->view);
    return true;
}

// ---- filing ---------------------------------------------------------------------------------------------------------

static bool check_printer(Arena *a, const NewPrintRequest *n, const PrinterProfile *profile, Err *err) {
    bool takes = profile->materials.len == 0;
    list_for(Str, material, &profile->materials) if (str_eq_nocase(*material, n->material)) takes = true;
    if (!takes) {
        Str list = str_join(a, profile->materials.items, profile->materials.len, S(", "));
        return fail(a, err, PRINT_REFUSED, "this printer does not take %.*s; it takes %.*s", STR_ARG(n->material),
                    STR_ARG(list));
    }
    if (n->preset_family.len && !str_eq(n->preset_family, profile->preset_family))
        return fail(a, err, PRINT_REFUSED, "the file was sliced with the %.*s presets but this printer uses %.*s",
                    STR_ARG(n->preset_family), STR_ARG(profile->preset_family));
    if (n->time_lapse && !profile->time_lapse)
        return fail(a, err, PRINT_REFUSED,
                    "the server cannot get time-lapses from this printer; file it without `time_lapse`");
    return true;
}

// The file itself, never the agent's description of it: reads it, checks it and summarizes it.
static bool check_gcode(PrintManager *m, Arena *a, const NewPrintRequest *n, const PrinterProfile *profile,
                        PrintRequest *request, Err *err) {
    Str data;
    if (!pm_read_blob(m, a, n->gcode.sha256, &data, err)) return false;
    Str sha256 = sha256_hex(a, data);
    if (!str_eq_nocase(sha256, n->gcode.sha256))
        return fail(a, err, PRINT_REFUSED, "the stored file %.*s does not match its SHA-256", STR_ARG(n->gcode.sha256));
    request->gcode = (BlobRef){
        .sha256 = sha256,
        .size = data.len,
        .name = n->gcode.name,
        .media_type = str_is_some(n->gcode.media_type) ? n->gcode.media_type : S("text/x.gcode"),
    };
    if (!utf8_valid(data)) return fail(a, err, PRINT_REFUSED, "the G-code is not valid text");
    GcodeReport report = {};
    if (m->config.analyze)
        m->config.analyze(m->config.analyze_ctx, a, data, profile, n->material, &report);
    else
        gcode_analyze(a, data, profile, n->material, &report);

    Buf failed = {};
    size_t failures = 0;
    list_for(GcodeCheck, check, &report.checks) {
        if (check->ok) continue;
        if (failures++) buf_str(&failed, S("; "));
        buf_str(&failed, check->name);
        buf_str(&failed, S(": "));
        buf_str(&failed, check->detail);
    }
    Str list = buf_take(&failed, a);
    if (failures) return fail(a, err, PRINT_REFUSED, "the G-code failed %zu check(s): %.*s", failures, STR_ARG(list));
    if (report.layers == 0 || !isfinite(report.filament_g) || report.filament_g <= 0.0F)
        return fail(a, err, PRINT_REFUSED, "the G-code prints nothing: no layers or no filament used");

    request->summary = (PrintSummary){
        .weight_g = report.filament_g,
        .time_s = report.time_s,
        .layers = report.layers,
        .material = n->material,
        .nozzle_c = report.max_nozzle_c,
        .bed_c = report.max_bed_c,
        .preset_family = profile->preset_family,
        .settings = n->settings,
    };
    bool sized = true;
    for (int axis = 0; axis < 3; axis++) {
        float size = report.bounds_mm[axis + 3] - report.bounds_mm[axis];
        request->summary.size_mm.v[axis] = size;
        if (!isfinite(size) || size < 0.0F) sized = false;
    }
    request->summary.size_mm.has = sized;
    if (!sized) request->summary.size_mm = (OptSize){};
    return true;
}

// `wanted`, or `wanted-2`, `wanted-3`, ...: the first name no other request for the printer ever had. The file of one
// that ended may still be on the printer. Callers hold `view`.
static Str free_file_name(const State *st, Arena *a, Str device_id, Str wanted) {
    Index *taken = index_new(a, st->requests.len);
    list_for(Rec *, rec, &st->requests) if (str_eq((*rec)->r.device_id, device_id))
        index_put(taken, printer_file(a, &(*rec)->r), 0);
    Str name = wanted;
    for (unsigned n = 2;; n++) {
        Buf file = {};
        buf_str(&file, name);
        buf_str(&file, S(".gcode"));
        size_t unused;
        bool used = index_get(taken, buf_take(&file, a), &unused);
        if (!used) return name;
        Buf next = {};
        buf_str(&next, wanted);
        buf_fmt(&next, "-%u", n);
        name = buf_take(&next, a);
    }
}

// Under the command lock, so two requests cannot take the same name.
static bool file_locked(PrintManager *m, Arena *a, const NewPrintRequest *n, PrintRequest *request, Err *err) {
    lock(&m->view);
    bool ok = true;
    if (str_is_some(n->spool_id)) {
        const Spool *spool = state_spool(&m->state, n->spool_id);
        if (!spool)
            ok = fail(a, err, PRINT_NOT_FOUND, "spool %.*s", STR_ARG(n->spool_id));
        else if (!str_eq_nocase(spool->material, n->material))
            ok = fail(a, err, PRINT_REFUSED, "spool %.*s is %.*s but the print is %.*s", STR_ARG(n->spool_id),
                      STR_ARG(spool->material), STR_ARG(n->material));
        else
            ok = pm_check_balance(a, spool, request->summary.weight_g, err);
    }
    if (ok) request->file_name = free_file_name(&m->state, a, n->device_id, n->file_name);
    unlock(&m->view);
    if (!ok) return false;

    Ts now = now_ms();
    request->id = id_new(a, PRINT_REQUEST_PREFIX);
    request->device_id = n->device_id;
    request->title = n->title;
    request->note = n->note;
    request->model = n->model;
    request->spool_id = n->spool_id;
    request->time_lapse = n->time_lapse;
    request->state = PRINT_DRAFTED;
    request->created = now;
    request->updated = now;
    request->reason = STR_NONE;
    // Filing is the agent's door, so the log records an agent.
    Event events[2] = {
        {.type = EVENT_PRINT_REQUEST_FILED, .print_request_filed = {*request}},
        {.type = EVENT_PRINT_REQUEST_MOVED,
         .print_request_moved = {.request_id = request->id, .to = PRINT_QUEUED, .reason = STR_NONE, .by = ACTOR_AGENT}},
    };
    return pm_commit(m, a, (StreamId){STREAM_PRINT_REQUEST, request->id}, events, 2, err);
}

bool print_file_request(PrintManager *m, Arena *a, const NewPrintRequest *n, PrintRequest *out, Err *err) {
    if (str_trim(n->title).len == 0) return fail(a, err, PRINT_REFUSED, "a print request needs a title");
    Printer *printer = pm_printer(m, a, n->device_id, err);
    if (!printer) return false;
    PrinterProfile profile = {};
    printer_profile(printer, a, &profile);
    printer_unref(printer);
    if (!check_printer(a, n, &profile, err)) return false;
    if (n->model && !blob_exists(m->blobs, n->model->sha256))
        return fail(a, err, PRINT_NOT_FOUND, "model file %.*s", STR_ARG(n->model->sha256));

    PrintRequest request = {};
    if (!check_gcode(m, a, n, &profile, &request, err)) return false;
    lock(&m->cmd);
    bool ok = file_locked(m, a, n, &request, err) && print_get(m, a, request.id, out, err);
    unlock(&m->cmd);
    return ok;
}

// ---- a person's decisions that start nothing ------------------------------------------------------------------------

static bool cancel_locked(PrintManager *m, Arena *a, Str id, Actor by, Err *err) {
    PrintRequest r = {};
    if (!pm_check_move(m, a, id, PRINT_CANCELLED, &r, err)) return false;
    // Nothing armed or running is an agent's to cancel.
    if (by == ACTOR_AGENT && r.state != PRINT_QUEUED)
        return fail(a, err, PRINT_REFUSED, "an agent can only cancel a request that waits in the queue; %.*s is %s",
                    STR_ARG(id), pm_state_word(r.state));
    if (r.state != PRINT_RUNNING) return pm_move(m, a, id, PRINT_CANCELLED, STR_NONE, by, err);

    Str reason = S("stopped while running");
    Printer *printer = devices_get(m->devices, r.device_id);
    if (printer) {
        // Before the stop, which may reset what the printer counts.
        DeviceStatus status = {};
        Err asked = {};
        if (printer_status(printer, a, &status, &asked)) pm_note_reach(m, a, &r, &status);
        Err stop = {};
        if (!printer_stop(printer, a, &stop)) {
            Str why = device_error_text(a, &stop);
            log_warn("request %.*s: printer did not confirm stop: %.*s", STR_ARG(id), STR_ARG(why));
            reason = str_fmt(a,
                             "cancelled on the server, but the printer did not confirm the stop (%.*s); check the "
                             "printer",
                             STR_ARG(why));
        }
        printer_unref(printer);
    } else {
        reason = S("cancelled on the server, but the printer is no longer registered; check the printer");
    }
    return pm_end_run(m, a, &r, PRINT_CANCELLED, reason, by, err);
}

bool print_cancel(PrintManager *m, Arena *a, Str id, Actor by, PrintRequest *out, Err *err) {
    lock(&m->cmd);
    bool ok = cancel_locked(m, a, id, by, err) && print_get(m, a, id, out, err);
    unlock(&m->cmd);
    return ok;
}

static int by_bytes(const void *left, const void *right) { return str_cmp(*(const Str *)left, *(const Str *)right); }

static bool same_ids(Arena *a, const StrList *left, const StrList *right) {
    if (left->len != right->len) return false;
    if (left->len == 0) return true;
    Str *l = arena_copy(a, left->items, left->len * sizeof(Str));
    Str *r = arena_copy(a, right->items, right->len * sizeof(Str));
    qsort(l, left->len, sizeof(Str), by_bytes);
    qsort(r, right->len, sizeof(Str), by_bytes);
    for (size_t i = 0; i < left->len; i++)
        if (!str_eq(l[i], r[i])) return false;
    return true;
}

static bool reorder_locked(PrintManager *m, Arena *a, const StrList *order, Err *err) {
    StrList previous = {};
    lock(&m->view);
    list_for(Str, id, &m->state.order) list_push(a, &previous, str_dup(a, *id));
    unlock(&m->view);
    if (!same_ids(a, &previous, order))
        return fail(a, err, PRINT_REFUSED,
                    "the new order must list every queued request exactly once, and nothing else");
    bool same = true;
    for (size_t i = 0; i < previous.len; i++)
        if (!str_eq(previous.items[i], order->items[i])) same = false;
    if (same) return true;
    Event e = {.type = EVENT_PRINT_QUEUE_REORDERED, .print_queue_reordered = {.order = *order, .previous = previous}};
    return pm_commit(m, a, (StreamId){STREAM_SERVER, STR_NONE}, &e, 1, err);
}

bool print_reorder(PrintManager *m, Arena *a, const StrList *order, Err *err) {
    lock(&m->cmd);
    bool ok = reorder_locked(m, a, order, err);
    unlock(&m->cmd);
    return ok;
}

static bool remove_locked(PrintManager *m, Arena *a, Str id, Actor by, Err *err) {
    PrintRequest r = {};
    if (!print_get(m, a, id, &r, err)) return false;
    if (r.state != PRINT_QUEUED)
        return fail(a, err, PRINT_REFUSED, "print request %.*s is %s, not waiting in the queue", STR_ARG(id),
                    pm_state_word(r.state));
    if (!pm_move(m, a, id, PRINT_CANCELLED, STR_NONE, by, err)) return false;
    lock(&m->view);
    DevRun *run = pm_run_find(m, r.device_id);
    if (run) pm_set_blocked(run, nullptr);
    unlock(&m->view);
    return true;
}

bool print_remove_from_queue(PrintManager *m, Arena *a, Str id, Actor by, PrintRequest *out, Err *err) {
    lock(&m->cmd);
    bool ok = remove_locked(m, a, id, by, err) && print_get(m, a, id, out, err);
    unlock(&m->cmd);
    return ok;
}
