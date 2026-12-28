// The rule the print manager exists for: nothing starts a print unless a person said the bed is clear and the filament
// is loaded, one confirmation starts at most one print, and nothing starts after a bed use the person did not see.
#include "_world.h"

#include <stdatomic.h>

#define HOUR (60 * 60 * 1000LL)

static const StartPrint BOTH = {.bed_clear = true, .filament_loaded = true};

// Every way a person's word can be incomplete.
static const StartPrint MISSING[] = {
    {.bed_clear = false, .filament_loaded = true},
    {.bed_clear = true, .filament_loaded = false},
    {.bed_clear = false, .filament_loaded = false},
    {.bed_clear = false, .filament_loaded = false, .level_bed = true},
};

static const char CONFIRM_TEXT[] =
    "refused: a person must confirm the bed is clear and the filament is loaded before a print starts";

static void at_clock(int64_t ms) { clock_set_for_test(true, BASE_MS + ms); }

static size_t starts(World *w) { return world_count_calls(w, "start"); }

static bool schedule(World *w, Str id, int64_t at_ms, StartPrint said, Err *err) {
    ScheduledStart out = {};
    return print_schedule(w->m, w->a, id, BASE_MS + at_ms, said, &out, err);
}

static size_t scheduled_count(World *w) {
    QueueView q;
    print_queue(w->m, w->a, &q);
    return q.scheduled.len;
}

TEST(start_next_needs_both_confirmations) {
    Arena *a = arena_new();
    World *w = world_simple(a, 1);
    Str id = world_file(w, 0, "bracket");
    int64_t head = world_head(w);
    for (size_t i = 0; i < COUNT_OF(MISSING); i++) {
        PrintRequest out = {};
        Err err = {};
        CHECK(!print_start_next(w->m, a, world_device(w, 0), MISSING[i], &out, &err));
        CHECK_STR(print_error_text(a, &err), str_from(CONFIRM_TEXT));
    }
    CHECK_INT(world_call_count(w), 0);
    CHECK_INT(world_head(w), head);
    CHECK_INT(world_state(w, id), PRINT_QUEUED);
    CHECK_INT(print_bed_uses(w->m, world_device(w, 0)), 0);
    world_free(w);
    arena_free(a);
}

TEST(start_request_needs_both_confirmations) {
    Arena *a = arena_new();
    World *w = world_simple(a, 1);
    Str id = world_file(w, 0, "bracket");
    int64_t head = world_head(w);
    for (size_t i = 0; i < COUNT_OF(MISSING); i++) {
        PrintRequest out = {};
        Err err = {};
        CHECK(!print_start_request(w->m, a, id, MISSING[i], &out, &err));
        CHECK_STR(print_error_text(a, &err), str_from(CONFIRM_TEXT));
    }
    CHECK_INT(world_call_count(w), 0);
    CHECK_INT(world_head(w), head);
    world_free(w);
    arena_free(a);
}

TEST(schedule_and_start_due_need_both_confirmations) {
    Arena *a = arena_new();
    World *w = world_simple(a, 1);
    Str id = world_file(w, 0, "bracket");
    int64_t head = world_head(w);
    for (size_t i = 0; i < COUNT_OF(MISSING); i++) {
        Err err = {};
        CHECK(!schedule(w, id, HOUR, MISSING[i], &err));
        CHECK_STR(print_error_text(a, &err), str_from(CONFIRM_TEXT));
    }
    CHECK_INT(world_head(w), head);
    CHECK_INT(scheduled_count(w), 0);
    // Nothing was confirmed, so nothing is ever due.
    at_clock(HOUR);
    print_start_due(w->m, BASE_MS + HOUR);
    CHECK_INT(world_call_count(w), 0);
    CHECK_INT(world_state(w, id), PRINT_QUEUED);
    world_free(w);
    arena_free(a);
}

TEST(a_scheduled_confirmation_starts_once) {
    Arena *a = arena_new();
    World *w = world_simple(a, 1);
    Str id = world_file(w, 0, "bracket");
    Err err = {};
    REQUIRE(schedule(w, id, HOUR, BOTH, &err));
    print_start_due(w->m, BASE_MS + HOUR - 1);
    CHECK_INT(starts(w), 0);
    at_clock(HOUR);
    print_start_due(w->m, BASE_MS + HOUR);
    CHECK_INT(starts(w), 1);
    CHECK_INT(world_state(w, id), PRINT_RUNNING);
    CHECK_INT(scheduled_count(w), 0);
    // The print ends and another request waits: the old confirmation does nothing for either.
    Str other = world_file(w, 0, "other");
    DeviceStatus finished = world_status(w, 0, PRINTER_FINISHED, SOME(OptF32, 1.0F), STR_NONE);
    print_observe_status(w->m, &finished, BASE_MS + HOUR);
    CHECK_INT(world_state(w, id), PRINT_DONE);
    for (int i = 0; i < 3; i++) print_start_due(w->m, BASE_MS + HOUR);
    CHECK_INT(starts(w), 1);
    CHECK_INT(world_state(w, other), PRINT_QUEUED);
    world_free(w);
    arena_free(a);
}

// A confirmed start that fails, however it fails, is over: nothing tries again on the same word.
TEST(a_failed_scheduled_start_is_not_tried_again) {
    static const struct {
        const char *call, *how;
        PrintState state;
    } failures[] = {
        {"upload", "unreachable", PRINT_QUEUED}, {"upload", "refused", PRINT_QUEUED},
        {"start", "refused", PRINT_QUEUED},      {"start", "unreachable", PRINT_FAILED},
        {"start", "other", PRINT_FAILED},
    };
    for (size_t i = 0; i < COUNT_OF(failures); i++) {
        Arena *a = arena_new();
        World *w = world_simple(a, 1);
        Str id = world_file(w, 0, "bracket");
        Err err = {};
        REQUIRE(schedule(w, id, HOUR, BOTH, &err));
        world_how(w, 0, failures[i].call, str_from(failures[i].how));
        at_clock(HOUR);
        print_start_due(w->m, BASE_MS + HOUR);
        CHECK_INT(world_state(w, id), failures[i].state);
        CHECK_INT(scheduled_count(w), 0);
        size_t calls = world_call_count(w);
        world_how(w, 0, failures[i].call, S("ok"));
        for (int tick = 0; tick < 3; tick++) print_start_due(w->m, BASE_MS + HOUR);
        CHECK_INT(world_call_count(w), calls);
        CHECK_INT(world_state(w, id), failures[i].state);
        world_free(w);
        arena_free(a);
    }
}

TEST(staging_and_watching_never_start) {
    Arena *a = arena_new();
    World *w = world_simple(a, 2);
    world_file(w, 0, "one");
    world_file(w, 0, "two");
    world_file(w, 1, "three");
    world_status(w, 1, PRINTER_FINISHED, (OptF32){}, STR_NONE);
    print_stage_queue(w->m);
    print_start_due(w->m, BASE_MS);
    w->config.queue_interval = 5;
    Err err = {};
    REQUIRE(world_restart(w, &err));
    print_watch(w->m);
    sleep_ms(150);
    print_unwatch(w->m);
    CHECK(world_count_calls(w, "upload") >= 3);
    CHECK_INT(starts(w), 0);
    CHECK_INT(print_waiting(w->m), 3);
    world_free(w);
    arena_free(a);
}

// A job someone else ran on the bed voids the scheduled start, whatever the printer says afterwards.
TEST(a_job_seen_voids_the_schedule) {
    static const PrinterState jobs[] = {PRINTER_PREPARING, PRINTER_PRINTING, PRINTER_PAUSED};
    for (size_t i = 0; i < COUNT_OF(jobs); i++) {
        Arena *a = arena_new();
        World *w = world_simple(a, 1);
        Str id = world_file(w, 0, "bracket");
        Err err = {};
        REQUIRE(schedule(w, id, HOUR, BOTH, &err));
        DeviceStatus job = world_status(w, 0, jobs[i], (OptF32){}, S("strange.gcode"));
        print_observe_status(w->m, &job, BASE_MS);
        CHECK_INT(scheduled_count(w), 0);
        DeviceStatus idle = world_status(w, 0, PRINTER_IDLE, (OptF32){}, STR_NONE);
        print_observe_status(w->m, &idle, BASE_MS);
        at_clock(HOUR);
        print_start_due(w->m, BASE_MS + HOUR);
        CHECK_INT(starts(w), 0);
        CHECK_INT(print_bed_uses(w->m, world_device(w, 0)), 1);
        world_free(w);
        arena_free(a);
    }
}

// The same when the log could not be written at the moment the job was seen: the Rust server would then have started
// the scheduled print onto the other one.
TEST(a_job_seen_while_the_log_fails_still_voids_the_schedule) {
    Arena *a = arena_new();
    World *w = world_simple(a, 1);
    Str id = world_file(w, 0, "bracket");
    Err err = {};
    REQUIRE(schedule(w, id, HOUR, BOTH, &err));
    events_fail_for_test(w->events, "disk full");
    DeviceStatus job = world_status(w, 0, PRINTER_PRINTING, (OptF32){}, S("strange.gcode"));
    print_observe_status(w->m, &job, BASE_MS);
    DeviceStatus done = world_status(w, 0, PRINTER_FINISHED, (OptF32){}, STR_NONE);
    print_observe_status(w->m, &done, BASE_MS);
    CHECK(print_bed_uses(w->m, world_device(w, 0)) > 0);
    at_clock(HOUR);
    print_start_due(w->m, BASE_MS + HOUR);
    CHECK_INT(starts(w), 0);
    CHECK_INT(world_count_calls(w, "upload"), 0);
    // Once the log works again, the schedule is taken off.
    events_fail_for_test(w->events, nullptr);
    print_start_due(w->m, BASE_MS + HOUR);
    CHECK_INT(scheduled_count(w), 0);
    CHECK_INT(starts(w), 0);
    CHECK_INT(world_state(w, id), PRINT_QUEUED);
    world_free(w);
    arena_free(a);
}

typedef struct StartCall {
    World *w;
    Str id;
    Arena *a;
    bool ok;
    Err err;
    PrintRequest out;
} StartCall;

static void start_thread(void *arg) {
    StartCall *c = arg;
    c->ok = print_start_request(c->w->m, c->a, c->id, BOTH, &c->out, &c->err);
}

// The same hole for a start that is being sent: another job takes the printer and finishes while the log is broken.
TEST(a_job_seen_during_the_send_while_the_log_fails_stops_the_start) {
    Arena *a = arena_new();
    World *w = world_simple(a, 1);
    Str id = world_file(w, 0, "bracket");
    world_how(w, 0, "upload", S("hold"));
    StartCall c = {.w = w, .id = id, .a = arena_new()};
    Thread *t = thread_start("start", start_thread, &c);
    REQUIRE(world_wait_uploads(w, 0, 1));
    events_fail_for_test(w->events, "disk full");
    DeviceStatus job = world_status(w, 0, PRINTER_PRINTING, (OptF32){}, S("strange.gcode"));
    print_observe_status(w->m, &job, BASE_MS);
    DeviceStatus done = world_status(w, 0, PRINTER_FINISHED, (OptF32){}, STR_NONE);
    print_observe_status(w->m, &done, BASE_MS);
    events_fail_for_test(w->events, nullptr);
    world_release_upload(w, 0);
    thread_join(t);
    CHECK(!c.ok);
    CHECK_INT(starts(w), 0);
    arena_free(c.a);
    world_free(w);
    arena_free(a);
}

TEST(a_job_seen_while_the_file_is_read_stops_the_start) {
    Arena *a = arena_new();
    World *w = world_simple(a, 1);
    Str id = world_file(w, 0, "bracket");
    world_hold_read(w);
    StartCall c = {.w = w, .id = id, .a = arena_new()};
    Thread *t = thread_start("start", start_thread, &c);
    REQUIRE(world_wait_reads(w, 1));
    events_fail_for_test(w->events, "disk full");
    DeviceStatus job = world_status(w, 0, PRINTER_PRINTING, (OptF32){}, S("strange.gcode"));
    print_observe_status(w->m, &job, BASE_MS);
    events_fail_for_test(w->events, nullptr);
    world_status(w, 0, PRINTER_IDLE, (OptF32){}, STR_NONE);
    world_release_read(w);
    thread_join(t);
    CHECK(!c.ok);
    CHECK_STR(print_error_text(c.a, &c.err),
              S("refused: the printer was used while preparing the print; check the bed again"));
    CHECK_INT(world_call_count(w), 0);
    arena_free(c.a);
    world_free(w);
    arena_free(a);
}

// Each failure of an append leaves the memory as it was, and nothing is sent.
TEST(a_log_that_cannot_be_written_starts_nothing) {
    Arena *a = arena_new();
    World *w = world_simple(a, 1);
    Str id = world_file(w, 0, "bracket");
    events_fail_for_test(w->events, "disk full");
    PrintRequest out = {};
    Err err = {};
    CHECK(!print_start_next(w->m, a, world_device(w, 0), BOTH, &out, &err));
    CHECK_STR(print_error_text(a, &err), S("storage error: disk full"));
    CHECK(!schedule(w, id, HOUR, BOTH, &err));
    CHECK_INT(world_call_count(w), 0);
    CHECK_INT(world_state(w, id), PRINT_QUEUED);
    CHECK_INT(scheduled_count(w), 0);
    CHECK_INT(print_bed_uses(w->m, world_device(w, 0)), 0);
    world_free(w);
    arena_free(a);
}

TEST(restart_never_starts_on_its_own) {
    Arena *a = arena_new();
    World *w = world_simple(a, 1);
    Str id = world_file(w, 0, "bracket");
    world_how(w, 0, "upload", S("hold"));
    StartCall c = {.w = w, .id = id, .a = arena_new()};
    PrintManager *first = w->m;
    Thread *t = thread_start("start", start_thread, &c);
    REQUIRE(world_wait_uploads(w, 0, 1));
    Err err = {};
    REQUIRE(world_restart(w, &err));
    CHECK_INT(world_state(w, id), PRINT_FAILED);
    print_start_due(w->m, BASE_MS);
    print_stage_queue(w->m);
    CHECK_INT(starts(w), 0);
    // Release the old process so the test can end; what it does then is not part of this.
    w->m = first;
    events_fail_for_test(w->events, "the old process is gone");
    world_release_upload(w, 0);
    thread_join(t);
    arena_free(c.a);
    world_free(w);
    arena_free(a);
}

typedef struct Closing {
    PrintManager *m;
    atomic_bool done;
} Closing;

static void close_thread(void *arg) {
    Closing *c = arg;
    print_close(c->m);
    atomic_store(&c->done, true);
}

TEST(close_waits_for_a_start_being_sent) {
    Arena *a = arena_new();
    World *w = world_simple(a, 1);
    Str id = world_file(w, 0, "bracket");
    world_how(w, 0, "upload", S("hold"));
    StartCall c = {.w = w, .id = id, .a = arena_new()};
    Thread *t = thread_start("start", start_thread, &c);
    REQUIRE(world_wait_uploads(w, 0, 1));
    Closing closing = {.m = w->m};
    Thread *closer = thread_start("close", close_thread, &closing);
    sleep_ms(60);
    CHECK(!atomic_load(&closing.done));
    CHECK_INT(starts(w), 0);
    world_release_upload(w, 0);
    thread_join(closer);
    thread_join(t);
    CHECK(c.ok);
    CHECK_INT(starts(w), 1);
    w->manager_count = 0; // closed by this test
    arena_free(c.a);
    world_free(w);
    arena_free(a);
}

TEST(a_send_timeout_is_said_as_the_rust_server_said_it) {
    static const struct {
        int64_t ms;
        const char *text;
    } limits[] = {{30, "30ms"}, {1050, "1.05s"}, {1000, "1s"}};
    for (size_t i = 0; i < COUNT_OF(limits); i++) {
        Arena *a = arena_new();
        World *w = world_simple(a, 1);
        Str id = world_file(w, 0, "bracket");
        w->config.send_timeout = limits[i].ms;
        Err err = {};
        REQUIRE(world_restart(w, &err));
        world_how(w, 0, "upload", S("hold"));
        PrintRequest out = {};
        CHECK(!print_start_next(w->m, a, world_device(w, 0), BOTH, &out, &err));
        CHECK_STR(print_error_text(a, &err),
                  str_fmt(a, "sending the file to the printer failed: not done within %s", limits[i].text));
        CHECK_INT(world_state(w, id), PRINT_QUEUED);
        CHECK_INT(starts(w), 0);
        world_free(w);
        arena_free(a);
    }
}

TEST(watchers_follow_a_printer_until_it_is_gone) {
    Arena *a = arena_new();
    World *w = world_simple(a, 2);
    Str id = world_file(w, 0, "bracket");
    PrintRequest out = {};
    Err err = {};
    REQUIRE(print_start_next(w->m, a, world_device(w, 0), BOTH, &out, &err));
    world_status(w, 0, PRINTER_PRINTING, SOME(OptF32, 0.1F), STR_NONE);
    print_watch(w->m);
    print_watch(w->m); // a second call changes nothing
    sleep_ms(60);
    // A live update, not the poll, settles it.
    world_status(w, 0, PRINTER_PRINTING, SOME(OptF32, 0.5F), STR_NONE);
    world_status(w, 0, PRINTER_FINISHED, SOME(OptF32, 1.0F), STR_NONE);
    for (int i = 0; i < 500 && world_state(w, id) != PRINT_DONE; i++) sleep_ms(2);
    CHECK_INT(world_state(w, id), PRINT_DONE);
    devices_remove(w->devices, world_device(w, 1));
    sleep_ms(80);
    print_unwatch(w->m);
    CHECK(print_refresh_device(w->m, world_device(w, 0)));
    CHECK(!print_refresh_device(w->m, world_device(w, 1)));
    world_free(w);
    arena_free(a);
}

// ---- a job that ran unseen shows only as ended ----------------------------------------------------------------------

static const char SPENT[] = "the printer was used since this start was scheduled; check the bed again";

// The reason the last scheduled start was called off, which is what the person is told.
static Str called_off(World *w) {
    StoredEventList rows = {};
    Err err = {};
    if (!events_read_all(w->a, w->events, 0, UINT64_MAX, &rows, &err)) return STR_NONE;
    Str reason = STR_NONE;
    list_for(StoredEvent, row, &rows) if (row->event.type == EVENT_PRINT_START_UNSCHEDULED) reason =
        row->event.print_start_unscheduled.reason;
    return reason;
}

static void report(World *w, PrinterState state, Str file) {
    OptF32 progress = {};
    if (state == PRINTER_FINISHED) progress = (OptF32)SOME(OptF32, 1.0F);
    DeviceStatus s = world_status(w, 0, state, progress, file);
    print_observe_status(w->m, &s, now_ms());
}

// What happens between the confirmation and the scheduled time. `before` is what the printer shows at the confirmation.
typedef struct Meanwhile {
    const char *what;
    PrinterState before; // finished: old.gcode
    bool offline;        // the watchers see it go unreachable
    bool silent;         // only a try to start finds it unreachable
    bool restart;
    PrinterState after;
    const char *file; // the file after, when it shows one
    bool starts;
} Meanwhile;

static void meanwhile(World *w, const Meanwhile *t) {
    Str id = world_file(w, 0, "bracket");
    report(w, t->before, t->before == PRINTER_FINISHED ? S("old.gcode") : STR_NONE);
    Err err = {};
    REQUIRE(schedule(w, id, HOUR, BOTH, &err));
    if (t->offline) report(w, PRINTER_OFFLINE, STR_NONE);
    if (t->silent) {
        world_how(w, 0, "status", S("unreachable"));
        at_clock(HOUR);
        print_start_due(w->m, BASE_MS + HOUR);
        world_how(w, 0, "status", S("ok"));
        CHECK_INT(scheduled_count(w), 1);
    }
    if (t->restart) REQUIRE(world_restart(w, &err));
    Str file = t->file ? str_from(t->file) : STR_NONE;
    OptF32 progress = {};
    if (t->after == PRINTER_FINISHED) progress = (OptF32)SOME(OptF32, 1.0F);
    world_status(w, 0, t->after, progress, file); // the start itself asks; no watcher needed
    at_clock(HOUR);
    print_start_due(w->m, BASE_MS + HOUR);
    bool right = starts(w) == (t->starts ? 1 : 0) && world_state(w, id) == (t->starts ? PRINT_RUNNING : PRINT_QUEUED) &&
                 scheduled_count(w) == 0 && (t->starts || str_eq(called_off(w), str_from(SPENT)));
    if (!right) fprintf(stderr, "case: %s\n", t->what);
    CHECK(right);
}

TEST(a_job_ended_unseen_spends_the_confirmation) {
    static const Meanwhile cases[] = {
        {"ordinary", PRINTER_IDLE, .after = PRINTER_IDLE, .starts = true},
        {"ordinary, across a restart", PRINTER_IDLE, .restart = true, .after = PRINTER_IDLE, .starts = true},
        {"unreachable, whole job", PRINTER_IDLE, .offline = true, .after = PRINTER_FINISHED, .file = "usb.gcode"},
        {"unreachable to the start only", PRINTER_IDLE, .silent = true, .after = PRINTER_FINISHED, .file = "usb.gcode"},
        {"unreachable, whole job, restart", PRINTER_IDLE, .offline = true, .restart = true, .after = PRINTER_FINISHED,
         .file = "usb.gcode"},
        {"a restart, whole job", PRINTER_IDLE, .restart = true, .after = PRINTER_FINISHED, .file = "usb.gcode"},
        {"finished, same job", PRINTER_FINISHED, .after = PRINTER_FINISHED, .file = "old.gcode", .starts = true},
        {"finished, same job, restart", PRINTER_FINISHED, .restart = true, .after = PRINTER_FINISHED,
         .file = "old.gcode", .starts = true},
        {"finished, another job", PRINTER_FINISHED, .after = PRINTER_FINISHED, .file = "usb.gcode"},
        {"finished, another job, restart", PRINTER_FINISHED, .restart = true, .after = PRINTER_FINISHED,
         .file = "usb.gcode"},
        {"finished, short gap, restart", PRINTER_FINISHED, .offline = true, .restart = true, .after = PRINTER_FINISHED,
         .file = "old.gcode"},
        {"failed", PRINTER_IDLE, .after = PRINTER_ERROR, .file = "usb.gcode"},
    };
    for (size_t i = 0; i < COUNT_OF(cases); i++) {
        at_clock(0);
        Arena *a = arena_new();
        World *w = world_simple(a, 1);
        meanwhile(w, &cases[i]);
        world_free(w);
        arena_free(a);
    }
}

// The watcher reports the end before the time: the person is told at once.
TEST(an_ended_job_reported_calls_the_schedule_off_at_once) {
    static const PrinterState befores[] = {PRINTER_IDLE, PRINTER_FINISHED, PRINTER_BUSY};
    for (size_t i = 0; i < COUNT_OF(befores); i++) {
        at_clock(0);
        Arena *a = arena_new();
        World *w = world_simple(a, 1);
        Str id = world_file(w, 0, "bracket");
        report(w, befores[i], befores[i] == PRINTER_FINISHED ? S("old.gcode") : STR_NONE);
        Err err = {};
        REQUIRE(schedule(w, id, HOUR, BOTH, &err));
        // Anything else in between, and the same file ended is a new run of it.
        report(w, PRINTER_IDLE, STR_NONE);
        CHECK_INT(scheduled_count(w), 1);
        report(w, PRINTER_FINISHED, S("old.gcode"));
        CHECK_INT(scheduled_count(w), 0);
        CHECK_STR(called_off(w), str_from(SPENT));
        // Confirming again is a new word, about the bed as it is now.
        REQUIRE(schedule(w, id, HOUR, BOTH, &err));
        at_clock(HOUR);
        print_start_due(w->m, BASE_MS + HOUR);
        CHECK_INT(starts(w), 1);
        world_free(w);
        arena_free(a);
    }
}

// The printer showed old.gcode finished at the confirmation, then was not reached for a while: each gap is `before_ms`
// until the dropout is noticed and `after_ms` from then to the next status.
typedef struct Gap {
    const char *what;
    int64_t before_ms, after_ms;
    int times;
    const char *file; // shown after; null: old.gcode
    float progress;   // shown after; 0: as before
    uint32_t remaining_s, layer;
    bool silent; // only a try to start notices
    bool starts;
} Gap;

TEST(a_short_gap_keeps_the_confirmation_and_a_long_one_does_not) {
    static const Gap cases[] = {
        {"1 min 59 s", 0, 119000, 1, .starts = true},
        {"2 min 1 s", 0, 121000, 1},
        {"several short gaps", 0, 119000, 3, .starts = true},
        {"counted from the last status, not from noticing", 100000, 30000, 1},
        {"found by the start, short", 0, 119000, 1, .silent = true, .starts = true},
        {"found by the start, long", 0, 121000, 1, .silent = true},
        {"short, another file", 0, 1000, 1, .file = "usb.gcode"},
        {"short, other progress", 0, 1000, 1, .progress = 0.5F},
        {"short, other time left", 0, 1000, 1, .remaining_s = 60},
        {"short, other layer", 0, 1000, 1, .layer = 7},
    };
    for (size_t i = 0; i < COUNT_OF(cases); i++) {
        const Gap *t = &cases[i];
        at_clock(0);
        Arena *a = arena_new();
        World *w = world_simple(a, 1);
        Str id = world_file(w, 0, "bracket");
        report(w, PRINTER_FINISHED, S("old.gcode"));
        Err err = {};
        REQUIRE(schedule(w, id, HOUR, BOTH, &err));
        DeviceStatus after = world_status(w, 0, PRINTER_FINISHED, SOME(OptF32, t->progress > 0 ? t->progress : 1.0F),
                                          str_from(t->file ? t->file : "old.gcode"));
        if (t->remaining_s) after.remaining_s = (OptU32)SOME(OptU32, t->remaining_s);
        if (t->layer) after.layer = (OptU32)SOME(OptU32, t->layer);
        for (int gap = 0; gap < t->times; gap++) {
            atomic_fetch_add(&w->skipped_ms, t->before_ms);
            if (t->silent) {
                world_how(w, 0, "status", S("unreachable"));
                at_clock(HOUR);
                print_start_due(w->m, BASE_MS + HOUR);
                world_how(w, 0, "status", S("ok"));
            } else {
                report(w, PRINTER_OFFLINE, STR_NONE);
            }
            atomic_fetch_add(&w->skipped_ms, t->after_ms);
            world_set_status(w, 0, &after);
            if (!t->silent) print_observe_status(w->m, &after, now_ms());
        }
        at_clock(HOUR);
        print_start_due(w->m, BASE_MS + HOUR);
        bool right = starts(w) == (t->starts ? 1 : 0) && scheduled_count(w) == 0 &&
                     (t->starts || str_eq(called_off(w), str_from(SPENT)));
        if (!right) fprintf(stderr, "case: %s\n", t->what);
        CHECK(right);
        world_free(w);
        arena_free(a);
    }
}

TEST(a_job_ended_during_the_send_stops_the_start) {
    at_clock(0);
    Arena *a = arena_new();
    World *w = world_simple(a, 1);
    Str id = world_file(w, 0, "bracket");
    world_how(w, 0, "upload", S("hold"));
    StartCall c = {.w = w, .id = id, .a = arena_new()};
    Thread *t = thread_start("start", start_thread, &c);
    REQUIRE(world_wait_uploads(w, 0, 1));
    // Ran and ended while nobody looked: the printer is ready again.
    world_status(w, 0, PRINTER_FINISHED, SOME(OptF32, 1.0F), S("usb.gcode"));
    world_release_upload(w, 0);
    thread_join(t);
    CHECK(!c.ok);
    CHECK_STR(print_error_text(a, &c.err),
              S("refused: the printer was used while preparing the print; check the bed again"));
    CHECK_INT(starts(w), 0);
    CHECK_INT(world_state(w, id), PRINT_QUEUED);
    arena_free(c.a);
    world_free(w);
    arena_free(a);
}

TEST_MAIN
