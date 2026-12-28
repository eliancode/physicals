// The server's own lines in the memory of the physical world: every print that ends, so "what has been printed" is
// complete even when no agent was there to write it down. Agents add how it turned out (`record_observation`).
//
// With the opt-in print log on (`[print_log]`), it also writes each print's `print` line there, and with
// `photos = true` it has the print photographed from its start to its end (photos.c).
//
// It listens to the live event feed. A print that ends while the server is down is not recorded.
#include "server.h"

#define COMPONENT "server::memory"

enum { MAX_TEXT_CHARS = 500 };

struct PrintLogger {
    EventStore *events;
    WorldLog *world;
    PrintManager *printing;
    Devices *devices;    // names the printer on a print line
    PrintLog *log;       // null when the print log is off
    PrintPhotos *photos; // null unless the person switched photos on
    Sub *sub;
    int64_t after;
    Cancel *stop;
    Thread *thread;
    // What a print used is logged just before it ends. Only the logger's thread touches these.
    char *used_id; // malloc; null: nothing
    size_t used_id_len;
    OptF32 used_g;
};

// One line a person or agent can read at a glance. Only what the server knows: it cannot see the part.
static Str ended_text(Arena *a, const PrintRequest *r, PrintState to, Str reason) {
    uint32_t minutes = r->summary.time_s / 60 + (r->summary.time_s % 60 != 0);
    Str what = str_fmt(a, "\"%.*s\" on %.*s (%.0f g %.*s, ~%u min)", STR_ARG(r->title), STR_ARG(r->device_id),
                       (double)r->summary.weight_g, STR_ARG(r->summary.material), minutes);
    Str why = str_is_some(reason) ? reason : S("no reason was recorded");
    Str text;
    if (to == PRINT_DONE)
        text = str_fmt(a, "Printed %.*s. How it turned out is not recorded yet.", STR_ARG(what));
    else if (to == PRINT_FAILED)
        text = str_fmt(a, "Print FAILED: %.*s: %.*s", STR_ARG(what), STR_ARG(why));
    else
        text = str_fmt(a, "Print stopped part-way: %.*s: %.*s", STR_ARG(what), STR_ARG(why));
    if (utf8_count(text) <= MAX_TEXT_CHARS) return text;
    Str head = str_chars(text, 0, MAX_TEXT_CHARS - 1);
    return str_fmt(a, "%.*s\u2026", STR_ARG(head));
}

// The print's line in the print log. What the server cannot look up stays null.
static void log_print(PrintLogger *l, Arena *a, const PrintRequest *r, PrintState to, Str reason, OptF32 used_g) {
    PrintOutcome outcome;
    if (!print_outcome_of(to, &outcome)) return;
    Printer *printer = devices_get(l->devices, r->device_id);
    Spool spool;
    bool has_spool = false;
    if (str_is_some(r->spool_id)) {
        SpoolList spools = {};
        print_spools(l->printing, a, &spools);
        list_for(const Spool, s, &spools) if (str_eq(s->id, r->spool_id)) {
            spool = *s;
            has_spool = true;
            break;
        }
    }
    PrintLogEntry entry = {.kind = LOG_PRINT};
    print_record_init(a, &entry.print, r, outcome, reason, printer ? &printer->info : nullptr,
                      has_spool ? &spool : nullptr, now_ms());
    entry.print.used_g = used_g;
    Err err = {};
    if (!print_log_append(l->log, a, &entry, &err))
        log_warn("recording the print in the print log failed: %.*s request=%.*s", STR_ARG(err.msg), STR_ARG(r->id));
    printer_unref(printer); // after the append: the record may point into it
}

// `to` and `reason` come from the event: the log is heard a moment before the print manager shows the new state. A
// cancel with a reason stopped a running print; without one, the request only left the queue and nothing was printed.
static void moved(PrintLogger *l, Arena *a, Str id, PrintState to, Str reason, OptF32 used_g) {
    if (l->photos) {
        if (to == PRINT_RUNNING) {
            PrintRequest r;
            Err err = {};
            if (print_get(l->printing, a, id, &r, &err))
                print_photos_start(l->photos, &r);
            else
                log_warn("a print started but could not be read: %.*s request=%.*s", STR_ARG(err.msg), STR_ARG(id));
        } else if (print_state_terminal(to)) {
            print_photos_stop(l->photos, id);
        }
    }
    if (!(to == PRINT_DONE || to == PRINT_FAILED || (to == PRINT_CANCELLED && str_is_some(reason)))) return;
    PrintRequest r;
    Err err = {};
    if (!print_get(l->printing, a, id, &r, &err)) {
        log_warn("a print ended but could not be read for the memory: %.*s request=%.*s", STR_ARG(err.msg),
                 STR_ARG(id));
        return;
    }
    Observation obs;
    observation_init(a, &obs, BY_SERVER, OBS_PRINT, ended_text(a, &r, to, reason));
    obs.print_request_id = r.id;
    if (!world_append(l->world, a, &obs, &err))
        log_warn("recording the print in the memory failed: %.*s request=%.*s", STR_ARG(err.msg), STR_ARG(id));
    if (l->log) log_print(l, a, &r, to, reason, used_g);
    if (l->photos) print_photos_after(l->photos, &r);
}

static void forget_used(PrintLogger *l) {
    free(l->used_id);
    l->used_id = nullptr;
    l->used_g = (OptF32){};
}

static void on_row(void *ctx, const StoredEvent *row) {
    PrintLogger *l = ctx;
    const Event *e = &row->event;
    if (e->type == EVENT_PRINT_FILAMENT_USED) {
        const PrintUse *u = &e->print_filament_used.usage;
        forget_used(l);
        l->used_id = xmalloc(u->request_id.len + 1);
        if (u->request_id.len) memcpy(l->used_id, u->request_id.ptr, u->request_id.len);
        l->used_id_len = u->request_id.len;
        l->used_g = u->grams;
    } else if (e->type == EVENT_PRINT_REQUEST_MOVED) {
        const struct EventPrintRequestMoved *m = &e->print_request_moved;
        OptF32 used_g = {};
        if (l->used_id && str_eq((Str){l->used_id, l->used_id_len}, m->request_id)) {
            used_g = l->used_g;
            forget_used(l);
        }
        Arena *a = arena_new();
        moved(l, a, m->request_id, m->to, m->reason, used_g);
        arena_free(a);
    }
}

static void follow(void *arg) {
    PrintLogger *l = arg;
    if (l->photos) print_photos_resume(l->photos);
    // What is already written when the server stops is still recorded.
    follow_events(l->events, l->sub, l->after, l->stop, true, on_row, l);
}

PrintLogger *print_logger_start(EventStore *events, WorldLog *world, PrintManager *printing, Devices *devices,
                                PrintLog *log, PrintPhotos *photos) {
    PrintLogger *l = xmalloc(sizeof *l);
    l->events = events;
    l->world = world;
    l->printing = printing;
    l->devices = devices;
    l->log = log;
    l->photos = photos;
    l->stop = cancel_new();
    Arena *a = arena_new();
    Err err = {};
    if (!events_head(a, events, &l->after, &err)) l->after = 0;
    arena_free(a);
    l->sub = events_subscribe(events); // here, so that nothing written after this call is missed
    l->thread = thread_start("print-logger", follow, l);
    return l;
}

void print_logger_stop(PrintLogger *l) {
    if (!l) return;
    cancel_fire(l->stop);
    thread_join(l->thread);
    sub_free(l->sub);
    cancel_unref(l->stop);
    forget_used(l);
    free(l);
}
