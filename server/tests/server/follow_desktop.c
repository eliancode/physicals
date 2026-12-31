// The desktop prompts: what is asked, what a press starts, and the follower loop they read the log with.
#include "_serve_shop.c" // NOLINT(bugprone-suspicious-include): every function in it is static

// ---- a desktop that writes down what it was asked
// --------------------------------------------------------------------

typedef struct Shown {
    Str title, body;
    size_t buttons;
} Shown;

typedef struct Recorder {
    Mutex mutex;
    Arena *a;
    LIST(Shown) shown;
    bool press; // press the button when there is one
    bool hold;  // answer only when cancelled
    Str ended;  // the print asked about; nobody presses faster than the print manager takes note of its end
    void (*before_press)(Shop *s);
    Shop *shop;
} Recorder;

static Str recorder_ask(void *ctx, Arena *a, Str title, Str body, const StrPair *actions, size_t count,
                        Cancel *cancel) {
    Recorder *r = ctx;
    lock(&r->mutex);
    list_push(r->a, &r->shown, (Shown){str_dup(r->a, title), str_dup(r->a, body), count});
    bool press = r->press, hold = r->hold;
    unlock(&r->mutex);
    if (hold) cancel_wait(cancel, 10000);
    if (!count || !press) return STR_NONE;
    for (int i = 0; i < 1000 && r->ended.len && shop_state(r->shop, r->ended) == PRINT_RUNNING; i++) sleep_ms(5);
    if (r->before_press) r->before_press(r->shop);
    return str_dup(a, actions[0].key);
}

static size_t shown(Recorder *r) {
    lock(&r->mutex);
    size_t n = r->shown.len;
    unlock(&r->mutex);
    return n;
}

static Shown shown_at(Recorder *r, size_t i) {
    lock(&r->mutex);
    Shown s = i < r->shown.len ? r->shown.items[i] : (Shown){S(""), S(""), 0};
    unlock(&r->mutex);
    return s;
}

typedef struct Prompts {
    Shop shop;
    Recorder desktop;
    BedPrompts *prompts;
} Prompts;

static void prompts_open(Prompts *p) {
    *p = (Prompts){};
    shop_open(&p->shop);
    mutex_init(&p->desktop.mutex);
    p->desktop.a = arena_new();
    p->desktop.shop = &p->shop;
}

static void prompts_start(Prompts *p) {
    p->prompts = bed_prompts_start(p->shop.events, p->shop.printing, (Desktop){recorder_ask, &p->desktop});
}

static void prompts_close(Prompts *p) {
    bed_prompts_stop(p->prompts);
    shop_close(&p->shop);
    arena_free(p->desktop.a);
}

// One print running, one queued behind it.
static void print_and_next(Prompts *p, Str *first, Str *next) {
    prompts_open(p);
    *first = shop_file(&p->shop, "Egg");
    *next = shop_file(&p->shop, "Pencil <1>");
    CHECK(shop_start(&p->shop, *first));
    p->desktop.ended = *first;
    prompts_start(p);
}

TEST(pressing_the_button_starts_the_print_it_names) {
    Prompts p;
    Str first, next;
    print_and_next(&p, &first, &next);
    p.desktop.press = true;
    shop_finish(&p.shop);
    UNTIL(shown(&p.desktop) == 1);
    Shown s = shown_at(&p.desktop, 0);
    CHECK_STR(s.title, S("Finished: Egg"));
    CHECK_STR(s.body, S("Next on cc2: Pencil <1> (30 min)\nClear the bed and check that PLA is loaded."));
    CHECK_INT(s.buttons, 1);
    UNTIL(shop_state(&p.shop, next) == PRINT_RUNNING);
    prompts_close(&p);
}

TEST(closing_it_starts_nothing) {
    Prompts p;
    Str first, next;
    print_and_next(&p, &first, &next);
    shop_finish(&p.shop);
    UNTIL(shown(&p.desktop) == 1);
    sleep_ms(100);
    CHECK_INT(shop_state(&p.shop, next), PRINT_QUEUED);
    prompts_close(&p);
}

TEST(an_empty_queue_asks_nothing) {
    Prompts p;
    prompts_open(&p);
    Str first = shop_file(&p.shop, "Egg");
    CHECK(shop_start(&p.shop, first));
    prompts_start(&p);
    shop_finish(&p.shop);
    CHECK_INT(shop_state(&p.shop, first), PRINT_DONE);
    sleep_ms(200);
    CHECK_INT(shown(&p.desktop), 0);
    prompts_close(&p);
}

TEST(a_start_that_did_not_happen_is_told) {
    Prompts p;
    prompts_open(&p);
    Str first = shop_file(&p.shop, "Egg <b>");
    prompts_start(&p);
    fake_inject_error(p.shop.printer, FAKE_START, DEVICE_REFUSED, S("no answer"));
    CHECK(!shop_start(&p.shop, first));
    UNTIL(shown(&p.desktop) == 1);
    Shown s = shown_at(&p.desktop, 0);
    CHECK_STR(s.title, S("Print not started"));
    CHECK(str_has(s.body, S("Egg <b> is back in the queue. Start it again when the bed is clear.\n")));
    CHECK(str_has(s.body, S("no answer")));
    CHECK_INT(s.buttons, 0);
    prompts_close(&p);
}

TEST(a_failure_with_nothing_queued_is_still_told) {
    Prompts p;
    prompts_open(&p);
    Str first = shop_file(&p.shop, "Egg");
    CHECK(shop_start(&p.shop, first));
    prompts_start(&p);
    shop_fail(&p.shop, "clog");
    UNTIL(shown(&p.desktop) == 1);
    Shown s = shown_at(&p.desktop, 0);
    CHECK_STR(s.title, S("Failed: Egg"));
    CHECK_STR(s.body, S("the printer reported an error: clog"));
    CHECK_INT(s.buttons, 0);
    prompts_close(&p);
}

TEST(a_stopped_print_asks_about_the_next_one) {
    Prompts p;
    Str first, next;
    print_and_next(&p, &first, &next);
    PrintRequest cancelled;
    Err err = {};
    CHECK(print_cancel(p.shop.printing, p.shop.a, first, ACTOR_PERSON, &cancelled, &err));
    UNTIL(shown(&p.desktop) == 1);
    CHECK_STR(shown_at(&p.desktop, 0).title, S("Stopped: Egg"));
    prompts_close(&p);
}

TEST(a_print_taken_out_of_the_queue_asks_nothing) {
    Prompts p;
    Str first, next;
    print_and_next(&p, &first, &next);
    PrintRequest removed;
    Err err = {};
    CHECK(print_remove_from_queue(p.shop.printing, p.shop.a, next, ACTOR_PERSON, &removed, &err));
    sleep_ms(200);
    CHECK_INT(shown(&p.desktop), 0);
    prompts_close(&p);
}

// Somebody starts a job on the printer's screen while the notification is up.
static void use_the_printer(Shop *s) {
    fake_set_state(s->printer, PRINTER_PRINTING);
    shop_observe(s);
    fake_set_state(s->printer, PRINTER_IDLE);
    shop_observe(s);
}

TEST(a_press_after_the_printer_was_used_starts_nothing) {
    Prompts p;
    Str first, next;
    print_and_next(&p, &first, &next);
    p.desktop.press = true;
    p.desktop.before_press = use_the_printer;
    shop_finish(&p.shop);
    UNTIL(shown(&p.desktop) == 2);
    Shown s = shown_at(&p.desktop, 1);
    CHECK_STR(s.title, S("Not started"));
    CHECK_STR(s.body, S("The printer has been used since that notification, so check the bed and start again."));
    CHECK_INT(shop_state(&p.shop, next), PRINT_QUEUED);
    prompts_close(&p);
}

static void switch_off(Shop *s) { fake_set_state(s->printer, PRINTER_ERROR); }

TEST(a_refused_press_says_why) {
    Prompts p;
    Str first, next;
    print_and_next(&p, &first, &next);
    p.desktop.press = true;
    p.desktop.before_press = switch_off;
    shop_finish(&p.shop);
    UNTIL(shown(&p.desktop) == 2);
    Shown s = shown_at(&p.desktop, 1);
    CHECK_STR(s.title, S("Not started"));
    CHECK(str_starts(s.body, S("Pencil <1>: refused: ")));
    prompts_close(&p);
}

TEST(a_dropped_scheduled_start_is_told_but_not_one_the_person_called_off) {
    Prompts p;
    prompts_open(&p);
    Str first = shop_file(&p.shop, "Egg");
    prompts_start(&p);
    StartPrint said = {.bed_clear = true, .filament_loaded = true};
    ScheduledStart schedule;
    bool had;
    Err err = {};
    CHECK(print_schedule(p.shop.printing, p.shop.a, first, now_ms() + 3600000, said, &schedule, &err));
    CHECK(print_unschedule(p.shop.printing, p.shop.a, S("cc2"), S(UNSCHEDULED_BY_PERSON), &had, &schedule, &err));
    CHECK(print_schedule(p.shop.printing, p.shop.a, first, now_ms() + 3600000, said, &schedule, &err));
    CHECK(print_unschedule(p.shop.printing, p.shop.a, S("cc2"), S("no answer"), &had, &schedule, &err));
    UNTIL(shown(&p.desktop) >= 1);
    sleep_ms(100);
    CHECK_INT(shown(&p.desktop), 1);
    Shown s = shown_at(&p.desktop, 0);
    CHECK_STR(s.title, S("Scheduled start missed"));
    CHECK_STR(s.body, S("Egg is still queued.\nno answer"));
    prompts_close(&p);
}

TEST(stopping_ends_a_notification_that_waits_and_starts_nothing) {
    Prompts p;
    Str first, next;
    print_and_next(&p, &first, &next);
    p.desktop.press = true;
    p.desktop.hold = true;
    shop_finish(&p.shop);
    UNTIL(shown(&p.desktop) == 1);
    int64_t began = mono_ms();
    bed_prompts_stop(p.prompts);
    p.prompts = nullptr;
    CHECK(mono_ms() - began < 2000);
    CHECK_INT(shop_state(&p.shop, next), PRINT_QUEUED);
    prompts_close(&p);
}

// ---- the follower loop
// -----------------------------------------------------------------------------------------------

typedef struct Seen {
    EventStore *events;
    Sub *sub;
    Cancel *stop;
    bool drain;
    Mutex gate; // held by the test to make the follower fall behind
    Mutex mutex;
    int64_t rows, last;
    bool in_order;
} Seen;

static void see(void *ctx, const StoredEvent *row) {
    Seen *s = ctx;
    lock(&s->gate);
    unlock(&s->gate);
    lock(&s->mutex);
    if (row->seq != s->last + 1) s->in_order = false;
    s->last = row->seq;
    s->rows++;
    unlock(&s->mutex);
}

static void run_follower(void *arg) {
    Seen *s = arg;
    follow_events(s->events, s->sub, 0, s->stop, s->drain, see, s);
}

static int64_t rows_seen(Seen *s) {
    lock(&s->mutex);
    int64_t rows = s->rows;
    unlock(&s->mutex);
    return rows;
}

static void append(EventStore *events, int count) {
    Arena *a = arena_new();
    Event e = {.type = EVENT_SERVER_STARTED, .server_started = {S("t")}};
    for (int i = 0; i < count; i++) {
        arena_reset(a);
        Err err = {};
        if (!events_append(a, events, (StreamId){.kind = STREAM_SERVER}, &e, 1, nullptr, &err))
            die("append: %.*s", STR_ARG(err.msg));
    }
    arena_free(a);
}

TEST(a_follower_that_falls_behind_reads_what_it_missed_from_the_log) {
    Seen s = {.events = events_open_memory(), .stop = cancel_new(), .in_order = true};
    mutex_init(&s.gate);
    mutex_init(&s.mutex);
    append(s.events, 2); // written before the subscription
    s.sub = events_subscribe(s.events);
    lock(&s.gate);
    Thread *t = thread_start("follow", run_follower, &s);
    append(s.events, 3000); // more than a subscription holds
    unlock(&s.gate);
    UNTIL(rows_seen(&s) == 3002);
    append(s.events, 5);
    UNTIL(rows_seen(&s) == 3007);
    CHECK(s.in_order);
    cancel_fire(s.stop);
    thread_join(t);
    CHECK_INT(rows_seen(&s), 3007);
    sub_free(s.sub);
    cancel_unref(s.stop);
    events_close(s.events);
}

TEST(draining_handles_what_was_written_before_the_stop) {
    Seen s = {.events = events_open_memory(), .stop = cancel_new(), .drain = true, .in_order = true};
    mutex_init(&s.gate);
    mutex_init(&s.mutex);
    s.sub = events_subscribe(s.events);
    lock(&s.gate);
    Thread *t = thread_start("follow", run_follower, &s);
    append(s.events, 50);
    cancel_fire(s.stop);
    unlock(&s.gate);
    thread_join(t);
    CHECK_INT(rows_seen(&s), 50);
    sub_free(s.sub);
    cancel_unref(s.stop);
    events_close(s.events);
}

// ---- notify-send
// -----------------------------------------------------------------------------------------------------

static Str stub(Arena *a, Str dir, const char *process) { // each in a folder of its own
    return stand_in_process(a, path_join(a, dir, str_fmt(a, "%s/notify-send", process)), process);
}

PROCESS(pressed) { // and writes down what it was given
    Str log = env_get("NOTIFY_LOG");
    Err err = {};
    list_for(Str, arg, args) if (!file_append(a, log, str_fmt(a, "%.*s\n", STR_ARG(*arg)), &err)) return 9;
    puts("start");
    return 0;
}
PROCESS(dismissed) { return 0; }
PROCESS(no_bus) {
    puts("start");
    fputs("no bus\n", stderr);
    return 1;
}
PROCESS(waits) {
    sleep_ms(30000);
    puts("start");
    return 0;
}

TEST(notify_send_is_asked_with_the_button_and_says_what_was_pressed) {
    Arena *a = arena_new();
    Str dir = temp_dir(a, "physical-notify-");
    Str record = path_join(a, dir, S("log"));
    setenv("NOTIFY_LOG", str_c(a, record), 1);
    Desktop d = desktop_notify_send(stub(a, dir, "pressed"));
    StrPair button = {S("start"), S("Bed clear, print now")};
    CHECK_STR(d.ask(d.ctx, a, S("-t"), S("--body <b>"), &button, 1, nullptr), S("start"));
    Str log;
    Err err = {};
    CHECK(file_read(a, record, 4096, &log, &err));
    CHECK_STR(log, S("--app-name=Physical tools\n--icon=printer\n--urgency=critical\n--wait\n"
                     "--action=start=Bed clear, print now\n--\n-t\n--body &lt;b&gt;\n"));
    // Without a button nothing is waited for and nothing counts as pressed.
    CHECK_STR(d.ask(d.ctx, a, S("t"), S("b"), nullptr, 0, nullptr), STR_NONE);
    remove_tree(a, dir, &err);
    arena_free(a);
}

TEST(a_closed_or_failing_notification_is_not_a_press) {
    Arena *a = arena_new();
    Str dir = temp_dir(a, "physical-notify-");
    StrPair button = {S("start"), S("Go")};
    Desktop closed = desktop_notify_send(stub(a, dir, "dismissed"));
    CHECK_STR(closed.ask(closed.ctx, a, S("t"), S("b"), &button, 1, nullptr), STR_NONE);
    Desktop broken = desktop_notify_send(stub(a, dir, "no_bus"));
    CHECK_STR(broken.ask(broken.ctx, a, S("t"), S("b"), &button, 1, nullptr), STR_NONE);
    Desktop missing = desktop_notify_send(path_join(a, dir, S("nothing-here")));
    CHECK_STR(missing.ask(missing.ctx, a, S("t"), S("b"), &button, 1, nullptr), STR_NONE);
    // A title with a NUL byte cannot be passed on; nothing is shown and nothing is pressed.
    CHECK_STR(closed.ask(closed.ctx, a, (Str){"a\0b", 3}, S("b"), &button, 1, nullptr), STR_NONE);
    Err err = {};
    remove_tree(a, dir, &err);
    arena_free(a);
}

typedef struct Later {
    Cancel *cancel;
    int64_t ms;
} Later;

static void fire_later(void *arg) {
    Later *l = arg;
    sleep_ms(l->ms);
    cancel_fire(l->cancel);
}

TEST(a_waiting_notify_send_is_ended_by_the_cancel) {
    Arena *a = arena_new();
    Str dir = temp_dir(a, "physical-notify-");
    Desktop d = desktop_notify_send(stub(a, dir, "waits"));
    StrPair button = {S("start"), S("Go")};
    Later later = {cancel_new(), 200};
    Thread *t = thread_start("cancel", fire_later, &later);
    int64_t began = mono_ms();
    CHECK_STR(d.ask(d.ctx, a, S("t"), S("b"), &button, 1, later.cancel), STR_NONE);
    CHECK(mono_ms() - began < 5000);
    thread_join(t);
    cancel_unref(later.cancel);
    Err err = {};
    remove_tree(a, dir, &err);
    arena_free(a);
}

TEST_MAIN
