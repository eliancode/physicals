// Threads against each other. Whatever the order, one confirmation starts at most one print, one printer gets one job,
// and the log tells a story the state machine allows. Also run with -fsanitize=thread (see the report).
#include "_world.h"

#include <stdatomic.h>

#define HOUR (60 * 60 * 1000LL)
#define ROUNDS 25

static const StartPrint BOTH = {.bed_clear = true, .filament_loaded = true};

typedef enum Act { START_NEXT, START_REQUEST, START_DUE, CANCEL, OBSERVE, STAGE, READ } Act;

typedef struct Racer {
    World *w;
    Act act;
    Str id;
    int delay_us;
    atomic_bool *go, *stop;
    Thread *thread;
    bool ok;
} Racer;

static void wait_us(int us) {
    struct timespec t = {.tv_sec = us / 1000000, .tv_nsec = (long)(us % 1000000) * 1000};
    nanosleep(&t, nullptr);
}

static void race(void *arg) {
    Racer *r = arg;
    Arena *a = arena_new();
    PrintManager *m = r->w->m;
    Str device = world_device(r->w, 0);
    while (!atomic_load(r->go)) wait_us(10);
    wait_us(r->delay_us);
    PrintRequest out = {};
    Err err = {};
    switch (r->act) {
    case START_NEXT: r->ok = print_start_next(m, a, device, BOTH, &out, &err); break;
    case START_REQUEST: r->ok = print_start_request(m, a, r->id, BOTH, &out, &err); break;
    case START_DUE: print_start_due(m, BASE_MS + HOUR); break;
    case CANCEL: r->ok = print_cancel(m, a, r->id, ACTOR_PERSON, &out, &err); break;
    case STAGE: print_stage_queue(m); break;
    case OBSERVE:
        // What a watcher hears of the print we start ourselves.
        while (!atomic_load(r->stop)) {
            DeviceStatus s = {.device_id = device, .state = PRINTER_PREPARING, .ts = BASE_MS};
            print_observe_status(m, &s, BASE_MS);
            s.state = PRINTER_IDLE;
            print_observe_status(m, &s, BASE_MS);
            arena_reset(a);
        }
        break;
    case READ:
        while (!atomic_load(r->stop)) {
            QueueView q;
            print_queue(m, a, &q);
            PrintRequestList all;
            print_list(m, a, &all);
            DeviceAvailability v;
            print_availability(m, a, device, &v, &err);
            print_bed_uses(m, device);
            SpoolList spools;
            print_spools(m, a, &spools);
            arena_reset(a);
            wait_us(100);
        }
        break;
    }
    arena_free(a);
}

// Runs the racers at once. Those that loop (observe, read) stop when the others are done.
static void run(World *w, Racer *racers, size_t count) {
    atomic_bool go = false, stop = false;
    for (size_t i = 0; i < count; i++) {
        racers[i].w = w;
        racers[i].go = &go;
        racers[i].stop = &stop;
        racers[i].thread = thread_start("racer", race, &racers[i]);
    }
    atomic_store(&go, true);
    for (size_t i = 0; i < count; i++)
        if (racers[i].act != OBSERVE && racers[i].act != READ) thread_join(racers[i].thread);
    atomic_store(&stop, true);
    for (size_t i = 0; i < count; i++)
        if (racers[i].act == OBSERVE || racers[i].act == READ) thread_join(racers[i].thread);
}

// Replays the log with the state machine: every move allowed, never two jobs on a printer. Returns the arm count.
static size_t check_log(World *w) {
    Arena *a = arena_new();
    StoredEventList rows = {};
    Err err = {};
    if (!events_read_all(a, w->events, 0, UINT32_MAX, &rows, &err)) die("read: %.*s", STR_ARG(err.msg));
    State st;
    state_init(&st);
    size_t armed = 0;
    list_for(StoredEvent, row, &rows) {
        if (row->event.type == EVENT_PRINT_REQUEST_MOVED) {
            const struct EventPrintRequestMoved *moved = &row->event.print_request_moved;
            const Rec *rec = state_request(&st, moved->request_id);
            CHECK(rec != nullptr);
            if (rec) CHECK(print_state_can_become(rec->r.state, moved->to));
            if (moved->to == PRINT_ARMED) armed++;
        }
        state_apply(&st, row);
        size_t active = 0;
        list_for(Rec *, rec, &st.requests) if ((*rec)->r.state == PRINT_ARMED || (*rec)->r.state == PRINT_RUNNING)
            active++;
        CHECK(active <= 1);
    }
    state_free(&st);
    arena_free(a);
    return armed;
}

TEST(two_starts_at_once) {
    for (int round = 0; round < ROUNDS; round++) {
        Arena *a = arena_new();
        World *w = world_simple(a, 1);
        Str one = world_file(w, 0, "one");
        world_file(w, 0, "two");
        Racer racers[] = {
            {.act = START_NEXT},
            {.act = START_NEXT, .delay_us = round % 5 * 40},
            {.act = START_REQUEST, .id = one, .delay_us = round % 3 * 60},
            {.act = READ},
        };
        run(w, racers, COUNT_OF(racers));
        CHECK_INT(world_count_calls(w, "start"), 1);
        CHECK_INT((int)racers[0].ok + (int)racers[1].ok + (int)racers[2].ok, 1);
        CHECK_INT(check_log(w), 1);
        world_free(w);
        arena_free(a);
    }
}

TEST(cancel_while_sending) {
    int started = 0, cancelled_first = 0;
    for (int round = 0; round < ROUNDS * 2; round++) {
        Arena *a = arena_new();
        World *w = world_simple(a, 1);
        Str id = world_file(w, 0, "one");
        Racer racers[] = {
            {.act = START_REQUEST, .id = id},
            {.act = CANCEL, .id = id, .delay_us = round * 60},
            {.act = READ},
        };
        run(w, racers, COUNT_OF(racers));
        CHECK(racers[1].ok); // queued, armed and running can all be cancelled
        CHECK_INT(world_state(w, id), PRINT_CANCELLED);
        size_t starts = world_count_calls(w, "start");
        CHECK(starts <= 1);
        // A print that was started and then cancelled was stopped.
        CHECK_INT(world_count_calls(w, "stop"), starts);
        if (starts)
            started++;
        else
            cancelled_first++;
        check_log(w);
        world_free(w);
        arena_free(a);
    }
    printf("     cancel came first %d times, after the start %d times\n", cancelled_first, started);
}

TEST(a_start_while_a_scheduled_start_is_due) {
    for (int round = 0; round < ROUNDS; round++) {
        Arena *a = arena_new();
        World *w = world_simple(a, 1);
        Str first = world_file(w, 0, "first");
        Str later = world_file(w, 0, "later");
        ScheduledStart s = {};
        Err err = {};
        REQUIRE(print_schedule(w->m, a, later, BASE_MS + HOUR, BOTH, &s, &err));
        clock_set_for_test(true, BASE_MS + HOUR);
        Racer racers[] = {
            {.act = START_DUE, .delay_us = round % 7 * 50},
            {.act = START_NEXT, .delay_us = round % 4 * 80},
            {.act = START_DUE, .delay_us = round % 3 * 30},
            {.act = STAGE},
            {.act = READ},
        };
        run(w, racers, COUNT_OF(racers));
        CHECK_INT(world_count_calls(w, "start"), 1);
        CHECK_INT(check_log(w), 1);
        bool first_runs = world_state(w, first) == PRINT_RUNNING;
        CHECK(first_runs != (world_state(w, later) == PRINT_RUNNING));
        CHECK(first_runs == racers[1].ok);
        // Its confirmation is gone either way.
        QueueView q;
        print_queue(w->m, a, &q);
        CHECK_INT(q.scheduled.len, 0);
        world_free(w);
        arena_free(a);
    }
}

TEST(status_reports_from_another_thread) {
    for (int round = 0; round < ROUNDS; round++) {
        Arena *a = arena_new();
        World *w = world_simple(a, 1);
        Str id = world_file(w, 0, "one");
        w->config.start_grace = HOUR; // the idle reports are old news
        Err err = {};
        REQUIRE(world_restart(w, &err));
        Racer racers[] = {
            {.act = OBSERVE},
            {.act = START_REQUEST, .id = id, .delay_us = round * 40},
            {.act = READ},
        };
        run(w, racers, COUNT_OF(racers));
        CHECK(world_count_calls(w, "start") <= 1);
        check_log(w);
        world_free(w);
        arena_free(a);
    }
}

TEST(watchers_against_starts_and_cancels) {
    for (int round = 0; round < ROUNDS; round++) {
        Arena *a = arena_new();
        World *w = world_simple(a, 1);
        w->config.queue_interval = 1;
        w->config.poll_interval = 1;
        w->config.rescan_interval = 1;
        Err err = {};
        REQUIRE(world_restart(w, &err));
        Str id = world_file(w, 0, "one");
        ScheduledStart s = {};
        REQUIRE(print_schedule(w->m, a, id, BASE_MS + HOUR, BOTH, &s, &err));
        clock_set_for_test(true, BASE_MS + HOUR);
        print_watch(w->m);
        Racer racers[] = {
            {.act = START_REQUEST, .id = id, .delay_us = round * 50},
            {.act = CANCEL, .id = id, .delay_us = round * 90},
        };
        run(w, racers, COUNT_OF(racers));
        print_unwatch(w->m);
        CHECK(world_count_calls(w, "start") <= 1);
        CHECK(check_log(w) <= 1);
        world_free(w);
        arena_free(a);
    }
}

TEST_MAIN
