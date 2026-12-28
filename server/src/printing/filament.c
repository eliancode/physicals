// Spools, what a print used of one, and a spool's history.
//
// A finished print used its sliced weight. One that ended early used what its G-code extrudes up to the layer it
// reached. The log keeps the facts behind every figure (PrintUse), so print_spool_history can work a spool's balance
// out again at any time, from the rows alone.
#include "printing/internal.h"

#include <math.h>

#define CHECKPOINT 0.05F // log how far a print is each time it got this much further
#define HISTORY_PAGE 1000

static bool no_spool(Arena *a, Str id, Err *err) { return fail(a, err, PRINT_NOT_FOUND, "spool %.*s", STR_ARG(id)); }

static bool copy_spool(PrintManager *m, Arena *a, Str id, Spool *out) {
    lock(&m->view);
    const Spool *spool = state_spool(&m->state, id);
    if (spool) type_copy(a, &T_SPOOL, out, spool);
    unlock(&m->view);
    return spool != nullptr;
}

void print_spools(PrintManager *m, Arena *a, SpoolList *out) {
    *out = (SpoolList){};
    lock(&m->view);
    list_for(Spool *, spool, &m->state.spools) {
        Spool copy = {};
        type_copy(a, &T_SPOOL, &copy, *spool);
        list_push(a, out, copy);
    }
    unlock(&m->view);
}

bool print_add_spool(PrintManager *m, Arena *a, const AddSpool *n, Spool *out, Err *err) {
    Str material = str_trim(n->material);
    if (material.len == 0) return fail(a, err, PRINT_REFUSED, "a spool needs a material");
    if (!isfinite(n->initial_g) || n->initial_g <= 0.0F)
        return fail(a, err, PRINT_REFUSED, "a spool needs a starting weight above 0 g");
    float diameter = n->diameter_mm.has ? n->diameter_mm.v : 1.75F;
    if (!isfinite(diameter) || diameter <= 0.0F)
        return fail(a, err, PRINT_REFUSED, "the filament diameter must be above 0 mm");
    Spool spool = {
        .id = id_new(a, SPOOL_PREFIX),
        .material = str_dup(a, material),
        .color = str_dup(a, n->color),
        .brand = str_dup(a, n->brand),
        .diameter_mm = diameter,
        .initial_g = n->initial_g,
        .remaining_g = n->initial_g,
        .loaded_in = STR_NONE,
    };
    Event e = {.type = EVENT_SPOOL_ADDED, .spool_added = {spool}};
    lock(&m->cmd);
    bool ok = pm_commit(m, a, (StreamId){STREAM_SPOOL, spool.id}, &e, 1, err);
    unlock(&m->cmd);
    if (ok) *out = spool;
    return ok;
}

// Refuses while a print is armed or running on the printer. Callers hold `view`.
static bool idle_for(PrintManager *m, Arena *a, Str device_id, const char *where, const char *what, Err *err) {
    const Rec *active = state_active_on(&m->state, device_id);
    if (!active) return true;
    return fail(a, err, PRINT_REFUSED, "print request %.*s is %s %s; %s after the print ends", STR_ARG(active->r.id),
                pm_state_word(active->r.state), where, what);
}

typedef struct Loading {
    Str spool_id, device_id;
} Loading;

// What has to be written to put the spool there: at most the other one out and this one in. Callers hold `view`.
static bool plan_loading(const State *st, Arena *a, Str spool_id, Str device_id, Loading out[2], size_t *count,
                         Err *err) {
    const Spool *spool = state_spool(st, spool_id);
    *count = 0;
    if (str_is_some(spool->loaded_in) == str_is_some(device_id) && str_eq(spool->loaded_in, device_id)) return true;
    // Swapping filament under a running job would charge the wrong spool.
    Str touched[2] = {spool->loaded_in, device_id};
    for (int i = 0; i < 2; i++) {
        if (!str_is_some(touched[i])) continue;
        const Rec *active = state_active_on(st, touched[i]);
        if (active)
            return fail(a, err, PRINT_REFUSED,
                        "print request %.*s is %s on that printer; change the spool after it ends",
                        STR_ARG(active->r.id), pm_state_word(active->r.state));
    }
    if (str_is_some(device_id)) {
        const Spool *other = state_spool_in(st, device_id);
        if (other) out[(*count)++] = (Loading){str_dup(a, other->id), STR_NONE};
    }
    out[(*count)++] = (Loading){str_dup(a, spool_id), str_dup(a, device_id)};
    return true;
}

// The spool is known, and the printer it should go into. Callers hold `cmd`, so neither changes after this.
static bool loadable(PrintManager *m, Arena *a, Str spool_id, Str device_id, Err *err) {
    lock(&m->view);
    bool known = state_spool(&m->state, spool_id) != nullptr;
    unlock(&m->view);
    if (!known) return no_spool(a, spool_id, err);
    if (!str_is_some(device_id)) return true;
    // Not under `view`: dropping the last reference to a printer waits for its driver.
    Printer *printer = pm_printer(m, a, device_id, err);
    if (!printer) return false;
    printer_unref(printer);
    return true;
}

bool print_load_spool(PrintManager *m, Arena *a, Str spool_id, Str device_id, Err *err) {
    Loading loading[2];
    size_t count = 0;
    lock(&m->cmd);
    bool ok = loadable(m, a, spool_id, device_id, err);
    if (ok) {
        lock(&m->view);
        ok = plan_loading(&m->state, a, spool_id, device_id, loading, &count, err);
        unlock(&m->view);
    }
    for (size_t i = 0; ok && i < count; i++) {
        Event e = {.type = EVENT_SPOOL_LOADED,
                   .spool_loaded = {.spool_id = loading[i].spool_id, .device_id = loading[i].device_id}};
        ok = pm_commit(m, a, (StreamId){STREAM_SPOOL, loading[i].spool_id}, &e, 1, err);
    }
    unlock(&m->cmd);
    return ok;
}

static bool check_weight(PrintManager *m, Arena *a, Str spool_id, float grams, float *previous, Err *err) {
    const Spool *spool = state_spool(&m->state, spool_id);
    if (!spool) return no_spool(a, spool_id, err);
    if (!(grams >= 0.0F && grams <= spool->initial_g)) {
        Buf msg = {};
        buf_f32(&msg, grams);
        buf_str(&msg, S(" g cannot be left on a spool that had "));
        buf_f32(&msg, spool->initial_g);
        buf_str(&msg, S(" g when new; give the filament alone, without the weight of the empty spool"));
        Str text = buf_take(&msg, a);
        return fail(a, err, PRINT_REFUSED, "%.*s", STR_ARG(text));
    }
    // The whole print is deducted when it ends, also the part that was already off the scale.
    if (str_is_some(spool->loaded_in) && !idle_for(m, a, spool->loaded_in, "with this spool", "set its weight", err))
        return false;
    *previous = spool->remaining_g;
    return true;
}

bool print_set_spool_weight(PrintManager *m, Arena *a, Str spool_id, float remaining_g, Str note, Actor by, Spool *out,
                            Err *err) {
    Str said = str_is_some(note) ? str_trim(note) : STR_NONE;
    if (said.len == 0) said = STR_NONE;
    float previous = 0;
    lock(&m->cmd);
    lock(&m->view);
    bool ok = check_weight(m, a, spool_id, remaining_g, &previous, err);
    unlock(&m->view);
    if (ok) {
        Event e = {
            .type = EVENT_SPOOL_WEIGHED,
            .spool_weighed = {
                .spool_id = spool_id, .remaining_g = remaining_g, .previous_g = previous, .note = said, .by = by}};
        ok = pm_commit(m, a, (StreamId){STREAM_SPOOL, spool_id}, &e, 1, err);
        ok = ok && (copy_spool(m, a, spool_id, out) || no_spool(a, spool_id, err));
    }
    unlock(&m->cmd);
    return ok;
}

static bool removable(PrintManager *m, Arena *a, Str spool_id, Err *err) {
    const Spool *spool = state_spool(&m->state, spool_id);
    if (!spool) return no_spool(a, spool_id, err);
    return !str_is_some(spool->loaded_in) || idle_for(m, a, spool->loaded_in, "with this spool", "remove it", err);
}

bool print_remove_spool(PrintManager *m, Arena *a, Str spool_id, Err *err) {
    lock(&m->cmd);
    lock(&m->view);
    bool ok = removable(m, a, spool_id, err);
    unlock(&m->view);
    if (ok) {
        Event e = {.type = EVENT_SPOOL_REMOVED, .spool_removed = {spool_id}};
        ok = pm_commit(m, a, (StreamId){STREAM_SPOOL, spool_id}, &e, 1, err);
    }
    unlock(&m->cmd);
    return ok;
}

// ---- what a print used ----------------------------------------------------------------------------------------------

static Str file_of_path(Str path) {
    ptrdiff_t slash = str_rfind_char(path, '/');
    return slash < 0 ? path : str_from_pos(path, (size_t)slash + 1);
}

// How far `status` says `request` is. False when it is about another file, or a state in which printers report no
// progress or an old one.
static bool reach_in(Arena *a, const DeviceStatus *status, const PrintRequest *request, PrintReach *out) {
    bool same_file = !str_is_some(status->job_file) || str_eq(file_of_path(status->job_file), printer_file(a, request));
    bool tells = status->state == PRINTER_PRINTING || status->state == PRINTER_PAUSED ||
                 status->state == PRINTER_FINISHED || status->state == PRINTER_ERROR;
    if (!same_file || !tells) return false;
    *out = (PrintReach){.layer = status->layer, .total_layers = status->total_layers, .progress = status->progress};
    return true;
}

// The furthest report counts, because a printer may reset its counters when a job is stopped.
void pm_note_reach(PrintManager *m, Arena *a, const PrintRequest *request, const DeviceStatus *status) {
    PrintReach now;
    if (!reach_in(a, status, request, &now)) return;
    lock(&m->view);
    DevRun *run = pm_run(m, request->device_id);
    run->reach = reach_further(run->reach, now);
    unlock(&m->view);
}

// The furthest the running print is known to have got, before and after a restart of the server.
static PrintReach reach_of(PrintManager *m, const PrintRequest *request, PrintReach *logged, bool *has_logged) {
    lock(&m->view);
    const Rec *rec = state_request(&m->state, request->id);
    bool progressed = rec && rec->progressed;
    PrintReach before = progressed ? rec->reach : (PrintReach){};
    const DevRun *run = pm_run_find(m, request->device_id);
    PrintReach seen = run ? run->reach : (PrintReach){};
    unlock(&m->view);
    if (logged) *logged = before;
    if (has_logged) *has_logged = progressed;
    return reach_further(before, seen);
}

bool pm_checkpoint(PrintManager *m, Arena *a, const PrintRequest *request, Err *err) {
    PrintReach logged;
    bool has_logged;
    PrintReach reach = reach_of(m, request, &logged, &has_logged);
    OptF32 share = reach_share(reach);
    if (!share.has) return true;
    OptF32 before = has_logged ? reach_share(logged) : (OptF32){};
    if (before.has && share.v < before.v + CHECKPOINT) return true;
    Event e = {.type = EVENT_PRINT_PROGRESSED, .print_progressed = {.request_id = request->id, .reach = reach}};
    return pm_commit(m, a, (StreamId){STREAM_PRINT_REQUEST, request->id}, &e, 1, err);
}

// The share of the sliced weight extruded up to `layer`, from the G-code.
static OptF32 share_at_layer(PrintManager *m, const PrintRequest *request, uint32_t layer, OptU32 total_layers) {
    Arena *a = arena_new();
    OptF32 share = {};
    Str data;
    Err err = {};
    if (pm_fetch_verified(m, a, &request->gcode, &data, &err)) {
        FilamentByLayer layers = {};
        gcode_filament_by_layer(a, utf8_lossy(a, data), &layers);
        share = filament_through(&layers, layer, total_layers);
    } else {
        Str why = print_error_text(a, &err);
        log_warn("request %.*s: the G-code could not be read to see what the print used: %.*s", STR_ARG(request->id),
                 STR_ARG(why));
    }
    arena_free(a);
    return share;
}

// The grams a print used that finished (`whole`) or ended at `reach`.
static OptF32 grams_used(PrintManager *m, const PrintRequest *request, bool whole, PrintReach reach, UseBasis *basis) {
    float sliced = fmaxf(request->summary.weight_g, 0.0F);
    if (whole) {
        *basis = BASIS_WHOLE_PRINT;
        return SOME(OptF32, sliced);
    }
    if (reach.layer.has) {
        OptF32 share = share_at_layer(m, request, reach.layer.v, reach.total_layers);
        if (share.has) {
            *basis = BASIS_LAYER;
            return SOME(OptF32, sliced * share.v);
        }
    }
    if (reach.progress.has) {
        float p = reach.progress.v;
        p = p < 0.0F ? 0.0F : p > 1.0F ? 1.0F : p;
        *basis = BASIS_PROGRESS;
        return SOME(OptF32, sliced * p);
    }
    *basis = BASIS_UNKNOWN;
    return (OptF32){};
}

bool pm_end_run(PrintManager *m, Arena *a, const PrintRequest *request, PrintState to, Str reason, Actor by, Err *err) {
    if (!pm_check_move(m, a, request->id, to, nullptr, err)) return false;
    PrintReach reach = reach_of(m, request, nullptr, nullptr);
    UseBasis basis;
    OptF32 grams = grams_used(m, request, to == PRINT_DONE, reach, &basis);
    lock(&m->view);
    const Spool *spool = state_spool_in(&m->state, request->device_id);
    Str spool_id = spool ? str_dup(a, spool->id) : STR_NONE;
    unlock(&m->view);
    if (!spool)
        log_info("request %.*s: no spool is recorded in the printer, so no filament was deducted",
                 STR_ARG(request->id));
    if (!grams.has)
        log_warn("request %.*s: nothing says how far this print got, so no filament was deducted",
                 STR_ARG(request->id));
    // The use first, so that whoever hears of the end already knows it. One append, so a crash cannot log one only.
    Event events[2] = {
        {.type = EVENT_PRINT_FILAMENT_USED,
         .print_filament_used = {{.request_id = request->id,
                                  .device_id = request->device_id,
                                  .spool_id = spool_id,
                                  .reach = reach,
                                  .basis = basis,
                                  .grams = grams}}},
        {.type = EVENT_PRINT_REQUEST_MOVED,
         .print_request_moved = {.request_id = request->id, .to = to, .reason = reason, .by = by}},
    };
    return pm_commit(m, a, (StreamId){STREAM_PRINT_REQUEST, request->id}, events, 2, err);
}

// ---- history --------------------------------------------------------------------------------------------------------

// What reading the log for one spool keeps track of. Its own projection: the live one is not touched.
typedef struct Replay {
    PrintManager *m;
    Str id;
    Arena *keep; // lives as long as the replay
    State state;
    StrList accounted; // requests that have a print_filament_used row
    LIST(DeviceStatus) last_status;
} Replay;

static SpoolChange print_line(Replay *r, const PrintUse *use) {
    const Rec *rec = state_request(&r->state, use->request_id);
    OptF32 again = use->grams;
    if (rec) {
        UseBasis basis;
        OptF32 grams = grams_used(r->m, &rec->r, use->basis == BASIS_WHOLE_PRINT, use->reach, &basis);
        // A worse basis means the G-code is gone. The logged figure is the better one then.
        if (basis == use->basis) again = grams;
    }
    return (SpoolChange){
        .kind = SPOOL_PRINT,
        .print = {.request_id = use->request_id,
                  .title = rec ? rec->r.title : STR_NONE,
                  .grams = use->grams,
                  .recalculated_g = again,
                  .basis = {true, use->basis},
                  .reach = &use->reach},
    };
}

// Before print_filament_used, a print that ended early left no row about its filament. The printer's last status may
// still say how far it got.
static bool ended_early(Replay *r, Arena *tmp, Str request_id, SpoolChange *out) {
    const Rec *rec = state_request(&r->state, request_id);
    if (!rec || rec->r.state != PRINT_RUNNING) return false;
    const Spool *loaded = state_spool_in(&r->state, rec->r.device_id);
    if (!loaded || !str_eq(loaded->id, r->id)) return false;
    PrintReach *reach = nullptr;
    list_for(DeviceStatus, s, &r->last_status) {
        if (!str_eq(s->device_id, rec->r.device_id)) continue;
        bool ended = s->state == PRINTER_FINISHED || s->state == PRINTER_ERROR;
        PrintReach found;
        if (ended && str_is_some(s->job_file) && reach_in(tmp, s, &rec->r, &found)) {
            reach = NEW(tmp, PrintReach);
            *reach = found;
        }
    }
    OptF32 again = {};
    if (reach) {
        UseBasis basis;
        again = grams_used(r->m, &rec->r, false, *reach, &basis);
    }
    *out = (SpoolChange){
        .kind = SPOOL_PRINT,
        .print = {.request_id = request_id, .title = rec->r.title, .recalculated_g = again, .reach = reach},
    };
    return true;
}

static void remember_status(Replay *r, const DeviceStatus *status) {
    DeviceStatus copy = {};
    type_copy(r->keep, &T_DEVICE_STATUS, &copy, status);
    list_for(DeviceStatus, s, &r->last_status) if (str_eq(s->device_id, copy.device_id)) {
        *s = copy;
        return;
    }
    list_push(r->keep, &r->last_status, copy);
}

// What `row` did to the spool, seen with the state before it. False: nothing.
static bool change_of(Replay *r, Arena *tmp, const StoredEvent *row, SpoolChange *out) {
    const Event *e = &row->event;
    switch (e->type) {
    case EVENT_SPOOL_ADDED:
        if (!str_eq(e->spool_added.spool.id, r->id)) return false;
        *out = (SpoolChange){.kind = SPOOL_ADDED, .added = {e->spool_added.spool.initial_g}};
        return true;
    case EVENT_SPOOL_LOADED: {
        if (!str_eq(e->spool_loaded.spool_id, r->id)) return false;
        Str device = e->spool_loaded.device_id;
        *out = str_is_some(device) ? (SpoolChange){.kind = SPOOL_LOADED, .loaded = {device}}
                                   : (SpoolChange){.kind = SPOOL_UNLOADED};
        return true;
    }
    case EVENT_SPOOL_WEIGHED:
        if (!str_eq(e->spool_weighed.spool_id, r->id)) return false;
        *out = (SpoolChange){.kind = SPOOL_WEIGHED,
                             .weighed = {.previous_g = e->spool_weighed.previous_g,
                                         .note = e->spool_weighed.note,
                                         .by = e->spool_weighed.by}};
        return true;
    case EVENT_SPOOL_REMOVED:
        if (!str_eq(e->spool_removed.spool_id, r->id)) return false;
        *out = (SpoolChange){.kind = SPOOL_REMOVED};
        return true;
    case EVENT_PRINT_FILAMENT_USED: {
        const PrintUse *use = &e->print_filament_used.usage;
        if (!strlist_has(&r->accounted, use->request_id))
            list_push(r->keep, &r->accounted, str_dup(r->keep, use->request_id));
        if (!str_is_some(use->spool_id) || !str_eq(use->spool_id, r->id)) return false;
        *out = print_line(r, use);
        return true;
    }
    case EVENT_FILAMENT_USED: {
        if (!str_eq(e->filament_used.spool_id, r->id)) return false;
        Str request_id = e->filament_used.request_id;
        const Rec *rec = str_is_some(request_id) ? state_request(&r->state, request_id) : nullptr;
        OptF32 grams = SOME(OptF32, e->filament_used.grams);
        *out = (SpoolChange){.kind = SPOOL_PRINT,
                             .print = {.request_id = request_id,
                                       .title = rec ? rec->r.title : STR_NONE,
                                       .grams = grams,
                                       .recalculated_g = grams,
                                       .basis = {true, BASIS_WHOLE_PRINT}}};
        return true;
    }
    case EVENT_PRINT_REQUEST_MOVED: {
        PrintState to = e->print_request_moved.to;
        Str request_id = e->print_request_moved.request_id;
        if ((to != PRINT_FAILED && to != PRINT_CANCELLED) || strlist_has(&r->accounted, request_id)) return false;
        return ended_early(r, tmp, request_id, out);
    }
    case EVENT_DEVICE_STATE_CHANGED: remember_status(r, &e->device_state_changed.status); return false;
    default: return false;
    }
}

// The balance from the last weighing (or the weight when new) and the prints since, and how many of those are unknown.
static void recalculate(SpoolHistory *h) {
    float left = h->spool.initial_g;
    uint32_t unknown = 0;
    list_for(SpoolEntry, entry, &h->entries) {
        if (entry->change.kind == SPOOL_WEIGHED) {
            left = entry->remaining_g;
            unknown = 0;
        } else if (entry->change.kind == SPOOL_PRINT) {
            OptF32 g =
                entry->change.print.recalculated_g.has ? entry->change.print.recalculated_g : entry->change.print.grams;
            if (g.has)
                left = fmaxf(left - g.v, 0.0F);
            else
                unknown++;
        }
    }
    h->recalculated_g = left;
    h->unknown_prints = unknown;
}

static void replay_row(Replay *r, Arena *tmp, Arena *a, const StoredEvent *row, SpoolHistory *out, bool *known) {
    SpoolChange change;
    bool changed = change_of(r, tmp, row, &change);
    // The change may point into the state that applying the row changes.
    SpoolEntry entry = {};
    if (changed) {
        SpoolEntry seen = {.ts = row->ts, .change = change};
        type_copy(a, &T_SPOOL_ENTRY, &entry, &seen);
    }
    state_apply(&r->state, row);
    const Spool *now = state_spool(&r->state, r->id);
    if (now) {
        type_copy(a, &T_SPOOL, &out->spool, now);
        *known = true;
    }
    if (changed && *known) {
        entry.remaining_g = out->spool.remaining_g;
        list_push(a, &out->entries, entry);
    }
}

// Reads the whole log and changes nothing.
bool print_spool_history(PrintManager *m, Arena *a, Str spool_id, SpoolHistory *out, Err *err) {
    *out = (SpoolHistory){};
    Replay r = {.m = m, .id = spool_id, .keep = arena_new()};
    state_init(&r.state);
    Arena *page = arena_new();
    bool known = false, ok = true;
    for (;;) {
        StoredEventList rows = {};
        Err store = {};
        if (!events_read_all(page, m->events, r.state.applied_seq, HISTORY_PAGE, &rows, &store)) {
            ok = pm_store_error(a, err, &store);
            break;
        }
        if (rows.len == 0) break;
        int64_t last = rows.items[rows.len - 1].seq;
        list_for(StoredEvent, row, &rows) replay_row(&r, page, a, row, out, &known);
        r.state.applied_seq = last;
        arena_reset(page);
    }
    arena_free(page);
    arena_free(r.keep);
    state_free(&r.state);
    if (ok && !known) return no_spool(a, spool_id, err);
    if (ok) recalculate(out);
    return ok;
}
