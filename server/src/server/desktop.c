// Desktop notifications for the print queue, and the loop with which the followers read the event log.
//
// When a print ends and something else is queued for that printer, the person gets a notification with one button:
// "Bed clear, print now". Pressing it is their statement that the bed is clear and the filament is loaded, and starts
// exactly the print the notification names. It is void if the printer has been used since. A scheduled start that is
// dropped is reported the same way, without a button.
//
// Only a press of the button counts: a click on the notification itself or closing it does nothing.
#include "server.h"

#include <errno.h>
#include <poll.h>
#include <signal.h>

#define COMPONENT "server::desktop"

// The id of the button. Not `default`, which a click on the notification's body would send.
#define ACTION "start"
#define BUTTON "Bed clear, print now"

enum { CATCH_UP_PAGE = 256, MAX_REASON_OUTPUT = 4096 };

// ---- following the log ----------------------------------------------------------------------------------------------

typedef struct Follower {
    EventStore *events;
    Cancel *stop;
    bool drain;
    int64_t seen;  // the last row handled
    int64_t limit; // when draining: the head at the moment `stop` fired
    bool stopping;
    void (*on_row)(void *ctx, const StoredEvent *row);
    void *ctx;
} Follower;

// Whether to go on. When draining, up to what was written when `stop` fired, so that a busy log cannot keep us.
static bool going(Follower *f) {
    if (!cancel_fired(f->stop)) return true;
    if (!f->drain) return false;
    if (!f->stopping) {
        f->stopping = true;
        Arena *a = arena_new();
        Err err = {};
        if (!events_head(a, f->events, &f->limit, &err)) f->limit = f->seen;
        arena_free(a);
    }
    return f->seen < f->limit;
}

static void handle(Follower *f, const StoredEvent *row) {
    if (row->seq <= f->seen) return;
    f->seen = row->seq;
    f->on_row(f->ctx, row);
}

static void catch_up(Follower *f) {
    Arena *page = arena_new();
    while (going(f)) {
        arena_reset(page);
        StoredEventList rows = {};
        Err err = {};
        if (!events_read_all(page, f->events, f->seen, CATCH_UP_PAGE, &rows, &err)) {
            log_warn("the event log could not be read, so some events are missed: %.*s", STR_ARG(err.msg));
            break;
        }
        if (!rows.len) break;
        for (size_t i = 0; i < rows.len && going(f); i++) handle(f, &rows.items[i]);
    }
    arena_free(page);
}

void follow_events(EventStore *events, Sub *sub, int64_t after, Cancel *stop, bool drain,
                   void (*on_row)(void *ctx, const StoredEvent *row), void *ctx) {
    Follower f = {.events = events, .stop = stop, .drain = drain, .seen = after, .on_row = on_row, .ctx = ctx};
    catch_up(&f); // what was written between reading `after` and subscribing
    while (going(&f)) {
        Msg *msg = nullptr;
        uint64_t missed = 0;
        SubResult got = sub_recv(sub, 0, &msg, &missed);
        if (got == SUB_OK) {
            handle(&f, msg_data(msg));
            msg_unref(msg);
        } else if (got == SUB_LAGGED) {
            log_debug("fell behind the live feed by %llu events; reading them from the log",
                      (unsigned long long)missed);
            catch_up(&f);
        } else if (got == SUB_CLOSED || cancel_fired(stop)) {
            break;
        } else {
            struct pollfd fds[2] = {{.fd = sub_fd(sub), .events = POLLIN}, {.fd = cancel_fd(stop), .events = POLLIN}};
            if (poll(fds, 2, -1) < 0 && errno != EINTR) sleep_ms(100);
        }
    }
}

// ---- notify-send ----------------------------------------------------------------------------------------------------

typedef struct NotifySend {
    size_t len;
    char program[];
} NotifySend;

static Str exit_status(Arena *a, const ProcResult *r) {
    if (r->signal) return str_fmt(a, "signal: %d", r->signal);
    return str_fmt(a, "exit status: %d", r->exit_code);
}

static Str notify_ask(void *ctx, Arena *a, Str title, Str body, const StrPair *actions, size_t count, Cancel *cancel) {
    const NotifySend *n = ctx;
    Str program = {n->program, n->len};
    ProcSpec spec = {
        .cwd = STR_NONE, .in = FD_NULL, .out = FD_PIPE, .err = FD_PIPE, .own_group = true, .die_with_parent = true};
    list_push(a, &spec.argv, program);
    list_push(a, &spec.argv, S("--app-name=Physical tools"));
    list_push(a, &spec.argv, S("--icon=printer"));
    if (count) {
        // Critical stays on screen until the person has seen it.
        list_push(a, &spec.argv, S("--urgency=critical"));
        list_push(a, &spec.argv, S("--wait"));
        for (size_t i = 0; i < count; i++)
            list_push(a, &spec.argv,
                      str_fmt(a, "--action=%.*s=%.*s", STR_ARG(actions[i].key), STR_ARG(actions[i].value)));
    }
    list_push(a, &spec.argv, S("--"));
    list_push(a, &spec.argv, title);
    list_push(a, &spec.argv, body);
    ProcLimits limits = {.max_out = MAX_REASON_OUTPUT, .max_err = MAX_REASON_OUTPUT, .cancel = cancel};
    ProcResult result = {};
    Err err = {};
    if (!proc_run(a, spec, limits, &result, &err)) {
        log_warn("desktop notification failed: could not run %.*s: %.*s", STR_ARG(program), STR_ARG(err.msg));
        return STR_NONE;
    }
    if (result.cancelled) return STR_NONE;
    if (result.exit_code != 0) {
        Str status = exit_status(a, &result), said = str_trim(utf8_lossy(a, result.err));
        log_warn("desktop notification failed: notify-send failed with %.*s: %.*s", STR_ARG(status), STR_ARG(said));
        return STR_NONE;
    }
    Str answer = str_trim(result.out);
    for (size_t i = 0; i < count; i++)
        if (str_eq(answer, actions[i].key)) return str_dup(a, actions[i].key);
    return STR_NONE;
}

Desktop desktop_notify_send(Str program) {
    // Lives as long as the process: notifications may be asked for until it ends.
    NotifySend *n = xmalloc(sizeof *n + program.len + 1);
    n->len = program.len;
    if (program.len) memcpy(n->program, program.ptr, program.len);
    return (Desktop){.ask = notify_ask, .ctx = n};
}

// ---- the prompts ----------------------------------------------------------------------------------------------------

struct BedPrompts {
    EventStore *events;
    PrintManager *printing;
    Desktop desktop;
    Sub *sub;
    int64_t after;
    Cancel *stop;
    Thread *follower;
    Mutex mutex; // guards asking
    Cond idle;
    int asking; // prompts that are not finished, each on a thread of its own
};

typedef enum PromptKind { PROMPT_ENDED, PROMPT_NOT_STARTED, PROMPT_START_DROPPED } PromptKind;

typedef struct Prompt {
    BedPrompts *b;
    Arena *a; // holds this
    PromptKind kind;
    PrintState to;
    Str id, why; // why: optional
} Prompt;

// Notification bodies may be read as markup, and titles come from agents.
static Str plain(Arena *a, Str s) {
    s = str_replace(a, s, S("&"), S("&amp;"));
    s = str_replace(a, s, S("<"), S("&lt;"));
    return str_replace(a, s, S(">"), S("&gt;"));
}

static void tell(Prompt *p, Str summary, Str body) {
    const Desktop *d = &p->b->desktop;
    d->ask(d->ctx, p->a, summary, plain(p->a, body), nullptr, 0, p->b->stop);
}

static Str title_of(Prompt *p) {
    PrintRequest r;
    Err err = {};
    return print_get(p->b->printing, p->a, p->id, &r, &err) ? r.title : p->id;
}

// A start the person confirmed did not happen. They may have walked away from the printer.
static void not_started(Prompt *p) {
    Str title = title_of(p);
    tell(p, S("Print not started"),
         str_fmt(p->a, "%.*s is back in the queue. Start it again when the bed is clear.\n%.*s", STR_ARG(title),
                 STR_ARG(p->why)));
}

static void start_dropped(Prompt *p) {
    Str title = title_of(p);
    tell(p, S("Scheduled start missed"), str_fmt(p->a, "%.*s is still queued.\n%.*s", STR_ARG(title), STR_ARG(p->why)));
}

// The ended request and what is next on its printer, unless nothing is queued or a start is already scheduled there.
static bool next_after(Prompt *p, PrintRequest *ended, PrintRequest *next) {
    Err err = {};
    if (!print_get(p->b->printing, p->a, p->id, ended, &err)) return false;
    QueueView view = {};
    print_queue(p->b->printing, p->a, &view);
    list_for(const ScheduledStart, s, &view.scheduled) if (str_eq(s->device_id, ended->device_id)) return false;
    list_for(const PrintRequest, r, &view.queue) if (str_eq(r->device_id, ended->device_id)) {
        *next = *r;
        return true;
    }
    return false;
}

// Ask whether the next print may start. `to` comes from the event: the log is written, and heard, a moment before the
// print manager shows the new state.
static void print_ended(Prompt *p) {
    BedPrompts *b = p->b;
    Arena *a = p->a;
    PrintRequest ended, next;
    if (!next_after(p, &ended, &next)) {
        // Nothing to start, but a failure is news: it may have been a start nobody was watching.
        PrintRequest r;
        Err err = {};
        if (p->to == PRINT_FAILED && print_get(b->printing, a, p->id, &r, &err))
            tell(p, str_fmt(a, "Failed: %.*s", STR_ARG(r.title)), str_is_some(p->why) ? p->why : S(""));
        return;
    }
    Str device = ended.device_id;
    uint64_t uses = print_bed_uses(b->printing, device);
    const char *how = p->to == PRINT_DONE ? "Finished" : p->to == PRINT_FAILED ? "Failed" : "Stopped";
    uint32_t minutes = next.summary.time_s / 60 + (next.summary.time_s % 60 != 0);
    Str body = str_fmt(a, "Next on %.*s: %.*s (%u min)\nClear the bed and check that %.*s is loaded.%s",
                       STR_ARG(device), STR_ARG(next.title), minutes, STR_ARG(next.summary.material),
                       next.time_lapse ? "\nThe printer's camera records a time-lapse." : "");
    StrPair button = {S(ACTION), S(BUTTON)};
    Str answer = b->desktop.ask(b->desktop.ctx, a, str_fmt(a, "%s: %.*s", how, STR_ARG(ended.title)), plain(a, body),
                                &button, 1, b->stop);
    // While the server stops, nothing new is started.
    if (!str_eq(answer, S(ACTION)) || cancel_fired(b->stop)) return;
    if (print_bed_uses(b->printing, device) != uses) {
        tell(p, S("Not started"),
             S("The printer has been used since that notification, so check the bed and start again."));
        return;
    }
    PrintRequest started;
    Err err = {};
    StartPrint said = {.bed_clear = true, .filament_loaded = true};
    if (print_start_request(b->printing, a, next.id, said, &started, &err)) {
        log_info("started from the desktop notification request=%.*s", STR_ARG(started.id));
        return;
    }
    Str why = print_error_text(a, &err);
    // A start that went back to the queue is told by its event.
    if (err.kind != PRINT_REFUSED) {
        log_warn("not started from the notification: %.*s request=%.*s", STR_ARG(why), STR_ARG(next.id));
        return;
    }
    tell(p, S("Not started"), str_fmt(a, "%.*s: %.*s", STR_ARG(next.title), STR_ARG(why)));
}

static void prompt_run(void *arg) {
    Prompt *p = arg;
    BedPrompts *b = p->b;
    switch (p->kind) {
    case PROMPT_ENDED: print_ended(p); break;
    case PROMPT_NOT_STARTED: not_started(p); break;
    case PROMPT_START_DROPPED: start_dropped(p); break;
    }
    arena_free(p->a);
    lock(&b->mutex);
    b->asking--;
    cond_wake(&b->idle);
    unlock(&b->mutex);
}

// Each on its own thread: a notification waits until the person answers it, and others must not wait for that.
static void ask_about(BedPrompts *b, PromptKind kind, Str id, PrintState to, Str why) {
    Arena *a = arena_new();
    Prompt *p = NEW(a, Prompt);
    *p = (Prompt){.b = b, .a = a, .kind = kind, .to = to, .id = str_dup(a, id), .why = str_dup(a, why)};
    lock(&b->mutex);
    b->asking++;
    unlock(&b->mutex);
    thread_detach(thread_start("bed-prompt", prompt_run, p));
}

static void on_row(void *ctx, const StoredEvent *row) {
    BedPrompts *b = ctx;
    const Event *e = &row->event;
    if (e->type == EVENT_PRINT_REQUEST_MOVED) {
        const struct EventPrintRequestMoved *m = &e->print_request_moved;
        if (m->to == PRINT_QUEUED && str_is_some(m->reason)) {
            ask_about(b, PROMPT_NOT_STARTED, m->request_id, m->to, m->reason);
        } else if (m->to == PRINT_DONE || m->to == PRINT_FAILED ||
                   // A cancel with a reason stopped a running print; without one it only left the queue.
                   (m->to == PRINT_CANCELLED && str_is_some(m->reason))) {
            ask_about(b, PROMPT_ENDED, m->request_id, m->to, m->reason);
        }
    } else if (e->type == EVENT_PRINT_START_UNSCHEDULED) {
        const struct EventPrintStartUnscheduled *u = &e->print_start_unscheduled;
        if (!str_eq(u->reason, S(UNSCHEDULED_BY_PERSON)))
            ask_about(b, PROMPT_START_DROPPED, u->request_id, PRINT_QUEUED, u->reason);
    }
}

static void follow(void *arg) {
    BedPrompts *b = arg;
    follow_events(b->events, b->sub, b->after, b->stop, false, on_row, b);
}

BedPrompts *bed_prompts_start(EventStore *events, PrintManager *printing, Desktop desktop) {
    BedPrompts *b = xmalloc(sizeof *b);
    b->events = events;
    b->printing = printing;
    b->desktop = desktop;
    b->stop = cancel_new();
    mutex_init(&b->mutex);
    cond_init(&b->idle);
    Arena *a = arena_new();
    Err err = {};
    if (!events_head(a, events, &b->after, &err)) b->after = 0;
    arena_free(a);
    b->sub = events_subscribe(events); // here, so that nothing written after this call is missed
    b->follower = thread_start("bed-prompts", follow, b);
    return b;
}

void bed_prompts_stop(BedPrompts *b) {
    if (!b) return;
    cancel_fire(b->stop); // ends the follower and the notifications that wait
    thread_join(b->follower);
    lock(&b->mutex);
    while (b->asking) cond_wait_ms(&b->idle, &b->mutex, -1); // a start that is being sent is finished first
    unlock(&b->mutex);
    sub_free(b->sub);
    cancel_unref(b->stop);
    pthread_cond_destroy(&b->idle);
    pthread_mutex_destroy(&b->mutex);
    free(b);
}
