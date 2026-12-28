// The projection: print requests, the queue order and the spools, rebuilt from the event log.
//
// state_apply is the single place an event changes anything. The manager appends events and then applies the stored
// rows it got back; opening a manager applies the whole log. So a replay always ends in the same state as the live run
// that wrote the log. It trusts the log: validation happens before an event is written, never when it is read.
#include "printing/internal.h"

#include <math.h>

void state_init(State *st) { *st = (State){.a = arena_new()}; }

void state_free(State *st) {
    arena_free(st->a);
    *st = (State){};
}

// Where `id` is, or would be, in the requests sorted by id.
static size_t request_at(const State *st, Str id) {
    size_t lo = 0, hi = st->requests.len;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (str_cmp(st->requests.items[mid]->r.id, id) < 0)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo;
}

static size_t spool_at(const State *st, Str id) {
    size_t lo = 0, hi = st->spools.len;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (str_cmp(st->spools.items[mid]->id, id) < 0)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo;
}

Rec *state_request(const State *st, Str id) {
    size_t at = request_at(st, id);
    return at < st->requests.len && str_eq(st->requests.items[at]->r.id, id) ? st->requests.items[at] : nullptr;
}

Spool *state_spool(const State *st, Str id) {
    size_t at = spool_at(st, id);
    return at < st->spools.len && str_eq(st->spools.items[at]->id, id) ? st->spools.items[at] : nullptr;
}

Rec *state_first_queued(const State *st, Str device_id, uint32_t *count) {
    Rec *first = nullptr;
    uint32_t n = 0;
    list_for(Str, id, &st->order) {
        Rec *rec = state_request(st, *id);
        if (!rec || !str_eq(rec->r.device_id, device_id)) continue;
        if (!first) first = rec;
        n++;
    }
    if (count) *count = n;
    return first;
}

Rec *state_active_on(const State *st, Str device_id) {
    list_for(Rec *, rec, &st->requests) {
        PrintState s = (*rec)->r.state;
        if ((s == PRINT_ARMED || s == PRINT_RUNNING) && str_eq((*rec)->r.device_id, device_id)) return *rec;
    }
    return nullptr;
}

Rec *state_running_on(const State *st, Str device_id) {
    list_for(Rec *, rec,
             &st->requests) if ((*rec)->r.state == PRINT_RUNNING && str_eq((*rec)->r.device_id, device_id)) return *rec;
    return nullptr;
}

Spool *state_spool_in(const State *st, Str device_id) {
    list_for(Spool *, spool,
             &st->spools) if (str_is_some((*spool)->loaded_in) && str_eq((*spool)->loaded_in, device_id)) return *spool;
    return nullptr;
}

const ScheduledStart *state_scheduled(const State *st, Str device_id) {
    list_for(ScheduledStart, s, &st->scheduled) if (str_eq(s->device_id, device_id)) return s;
    return nullptr;
}

const DeviceSeen *state_device(const State *st, Str device_id) {
    list_for(DeviceSeen, d, &st->devices) if (str_eq(d->id, device_id)) return d;
    return nullptr;
}

Str state_ended_job(Arena *a, const DeviceStatus *s) {
    if (s->state != PRINTER_FINISHED && s->state != PRINTER_ERROR) return STR_NONE;
    Str file = str_is_some(s->job_file) ? s->job_file : S("");
    return str_fmt(a, "%d %d %lld %lld %lld %.9g %.*s", (int)s->state, s->job_cancelled,
                   s->layer.has ? (long long)s->layer.v : -1, s->total_layers.has ? (long long)s->total_layers.v : -1,
                   s->remaining_s.has ? (long long)s->remaining_s.v : -1,
                   s->progress.has ? (double)s->progress.v : -1.0, STR_ARG(file));
}

static Bed *bed_find(const State *st, Str device_id) {
    list_for(Bed, bed, &st->beds) if (str_eq(bed->device_id, device_id)) return bed;
    return nullptr;
}

Bed *state_bed(State *st, Str device_id) {
    Bed *bed = bed_find(st, device_id);
    if (bed) return bed;
    list_push(st->a, &st->beds, (Bed){.device_id = str_dup(st->a, device_id)});
    return &st->beds.items[st->beds.len - 1];
}

static void word_sees(Word *word, const DeviceStatus *status, Str ended, int64_t now) {
    if (!status || status->state == PRINTER_OFFLINE) {
        // The gap is measured at the next status. With none received yet there is nothing to measure it from.
        if (!word->seen_at) word->ended = STR_NONE;
        return;
    }
    // Long enough unseen for a whole job: the same file ended may be a new run of it.
    if (word->seen_at && now - word->seen_at > SHORT_GAP_MS) word->ended = STR_NONE;
    if (now) word->seen_at = now;
    if (str_is_some(ended)) {
        if (!str_is_some(word->ended) || !str_eq(word->ended, ended)) word->spent = true;
        return;
    }
    // It shows something else: an ended job seen from now on may be a new run of the same file.
    word->ended = STR_NONE;
    if (pm_has_job(status->state)) word->spent = true;
}

void state_bed_sees(State *st, Str device_id, const DeviceStatus *status, int64_t now) {
    Bed *bed = bed_find(st, device_id);
    if (!bed) return;
    Arena *a = arena_new();
    Str ended = status ? state_ended_job(a, status) : STR_NONE;
    word_sees(&bed->scheduled, status, ended, now);
    word_sees(&bed->sending, status, ended, now);
    arena_free(a);
}

// ---- applying -------------------------------------------------------------------------------------------------------

static bool order_has(const State *st, Str id) { return strlist_has(&st->order, id); }

static void order_remove(State *st, Str id) {
    for (size_t i = st->order.len; i-- > 0;)
        if (str_eq(st->order.items[i], id)) list_remove(&st->order, i);
}

static void order_insert_first(State *st, Str id) {
    list_push(st->a, &st->order, id);
    memmove(st->order.items + 1, st->order.items, (st->order.len - 1) * sizeof(Str));
    st->order.items[0] = id;
}

static void put_request(State *st, const PrintRequest *request) {
    size_t at = request_at(st, request->id);
    Rec *rec = state_request(st, request->id);
    if (!rec) {
        rec = NEW(st->a, Rec);
        list_push(st->a, &st->requests, rec);
        memmove(st->requests.items + at + 1, st->requests.items + at, (st->requests.len - 1 - at) * sizeof(Rec *));
        st->requests.items[at] = rec;
    }
    type_copy(st->a, &T_PRINT_REQUEST, &rec->r, request);
    if (rec->r.state == PRINT_QUEUED) list_push(st->a, &st->order, rec->r.id);
}

static void move_request(State *st, const struct EventPrintRequestMoved *moved, Ts ts) {
    Rec *rec = state_request(st, moved->request_id);
    if (!rec) return;
    Str id = rec->r.id;
    PrintState from = rec->r.state, to = moved->to;
    rec->r.state = to;
    rec->r.updated = ts;
    if (print_state_terminal(to)) rec->progressed = false;
    // `reason` is why it ended badly, or why a start did not happen; a new start clears it.
    bool not_started = from == PRINT_ARMED && to == PRINT_QUEUED;
    if (not_started || (print_state_terminal(to) && to != PRINT_DONE))
        rec->r.reason = str_dup(st->a, moved->reason);
    else if (to == PRINT_ARMED)
        rec->r.reason = STR_NONE;
    if (not_started) {
        // It was about to print, so it is next again.
        order_remove(st, id);
        order_insert_first(st, id);
    } else if (to == PRINT_QUEUED) {
        if (!order_has(st, id)) list_push(st->a, &st->order, id);
    } else if (from == PRINT_QUEUED) {
        order_remove(st, id);
        for (size_t i = st->scheduled.len; i-- > 0;)
            if (str_eq(st->scheduled.items[i].request_id, id)) list_remove(&st->scheduled, i);
    }
}

// The listed requests that are in the queue come first, in the listed order; the others keep theirs after them.
static void reorder(State *st, const StrList *order) {
    Arena *tmp = arena_new();
    StrList next = {};
    // Only the state's own strings go into the queue: the event's are gone after this.
    list_for(Str, id, order) list_for(Str, own, &st->order) if (str_eq(*own, *id) && !strlist_has(&next, *own))
        list_push(tmp, &next, *own);
    list_for(Str, own, &st->order) if (!strlist_has(&next, *own)) list_push(tmp, &next, *own);
    if (next.len) memcpy(st->order.items, next.items, next.len * sizeof(Str));
    st->order.len = next.len;
    arena_free(tmp);
}

static void schedule(State *st, const ScheduledStart *start) {
    ScheduledStart copy = {};
    type_copy(st->a, &T_SCHEDULED_START, &copy, start);
    size_t at = 0;
    while (at < st->scheduled.len && str_cmp(st->scheduled.items[at].device_id, copy.device_id) < 0) at++;
    if (at < st->scheduled.len && str_eq(st->scheduled.items[at].device_id, copy.device_id)) {
        st->scheduled.items[at] = copy;
        return;
    }
    list_push(st->a, &st->scheduled, copy);
    memmove(st->scheduled.items + at + 1, st->scheduled.items + at,
            (st->scheduled.len - 1 - at) * sizeof(ScheduledStart));
    st->scheduled.items[at] = copy;
}

static void add_spool(State *st, const Spool *added) {
    Spool *spool = state_spool(st, added->id);
    if (!spool) {
        size_t at = spool_at(st, added->id);
        spool = NEW(st->a, Spool);
        list_push(st->a, &st->spools, spool);
        memmove(st->spools.items + at + 1, st->spools.items + at, (st->spools.len - 1 - at) * sizeof(Spool *));
        st->spools.items[at] = spool;
    }
    type_copy(st->a, &T_SPOOL, spool, added);
}

static void load_spool(State *st, Str spool_id, Str device_id) {
    // A printer holds one spool: whatever was in it comes out.
    if (str_is_some(device_id))
        list_for(Spool *, other, &st->spools) if (str_is_some((*other)->loaded_in) &&
                                                  str_eq((*other)->loaded_in, device_id) &&
                                                  !str_eq((*other)->id, spool_id))(*other)
            ->loaded_in = STR_NONE;
    Spool *spool = state_spool(st, spool_id);
    if (spool) spool->loaded_in = str_dup(st->a, device_id);
}

static void deduct(State *st, Str spool_id, float grams) {
    Spool *spool = state_spool(st, spool_id);
    if (spool) spool->remaining_g = fmaxf(spool->remaining_g - fmaxf(grams, 0.0F), 0.0F);
}

static void see_device(State *st, const DeviceStatus *status) {
    DeviceSeen *seen = nullptr;
    list_for(DeviceSeen, d, &st->devices) if (str_eq(d->id, status->device_id)) seen = d;
    if (!seen) {
        list_push(st->a, &st->devices, (DeviceSeen){.id = str_dup(st->a, status->device_id)});
        seen = &st->devices.items[st->devices.len - 1];
    }
    seen->state = status->state;
    seen->ended = state_ended_job(st->a, status);
    state_bed_sees(st, status->device_id, status, 0);
}

// A scheduled start is logged when the person confirms: their word starts with what the log last saw on the printer.
static void confirm_scheduled(State *st, Str device_id) {
    const DeviceSeen *seen = state_device(st, device_id);
    state_bed(st, device_id)->scheduled = (Word){.ended = seen ? seen->ended : STR_NONE};
}

void state_apply(State *st, const StoredEvent *row) {
    if (row->seq <= st->applied_seq) return;
    st->applied_seq = row->seq;
    const Event *e = &row->event;
    switch (e->type) {
    case EVENT_PRINT_REQUEST_FILED: put_request(st, &e->print_request_filed.request); break;
    case EVENT_PRINT_REQUEST_MOVED: move_request(st, &e->print_request_moved, row->ts); break;
    case EVENT_PRINT_QUEUE_REORDERED: reorder(st, &e->print_queue_reordered.order); break;
    case EVENT_PRINT_START_SCHEDULED:
        schedule(st, &e->print_start_scheduled.start);
        confirm_scheduled(st, e->print_start_scheduled.start.device_id);
        break;
    case EVENT_PRINT_START_UNSCHEDULED:
        for (size_t i = st->scheduled.len; i-- > 0;)
            if (str_eq(st->scheduled.items[i].device_id, e->print_start_unscheduled.device_id))
                list_remove(&st->scheduled, i);
        break;
    case EVENT_PRINT_PROGRESSED: {
        Rec *rec = state_request(st, e->print_progressed.request_id);
        if (rec) {
            rec->progressed = true;
            rec->reach = e->print_progressed.reach;
        }
        break;
    }
    case EVENT_SPOOL_ADDED: add_spool(st, &e->spool_added.spool); break;
    case EVENT_SPOOL_LOADED: load_spool(st, e->spool_loaded.spool_id, e->spool_loaded.device_id); break;
    case EVENT_FILAMENT_USED: deduct(st, e->filament_used.spool_id, e->filament_used.grams); break;
    case EVENT_PRINT_FILAMENT_USED: {
        const PrintUse *use = &e->print_filament_used.usage;
        if (str_is_some(use->spool_id) && use->grams.has) deduct(st, use->spool_id, use->grams.v);
        break;
    }
    case EVENT_SPOOL_WEIGHED: {
        Spool *spool = state_spool(st, e->spool_weighed.spool_id);
        if (spool) spool->remaining_g = e->spool_weighed.remaining_g;
        break;
    }
    case EVENT_SPOOL_REMOVED: {
        size_t at = spool_at(st, e->spool_removed.spool_id);
        if (state_spool(st, e->spool_removed.spool_id)) list_remove(&st->spools, at);
        break;
    }
    case EVENT_DEVICE_STATE_CHANGED: see_device(st, &e->device_state_changed.status); break;
    case EVENT_SERVER_STARTED:
    case EVENT_DEVICE_REGISTERED:
    case EVENT_DEVICE_REMOVED:
    case EVENT_UNKNOWN: break;
    }
}
