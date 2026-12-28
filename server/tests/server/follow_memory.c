// What is recorded of each print that ends (memory.c), and its photos (photos.c).
#include "_serve_shop.c" // NOLINT(bugprone-suspicious-include): every function in it is static

#include <stdatomic.h>

// ---- a camera for the fake printer
// -----------------------------------------------------------------------------------

static atomic_int shots;
static atomic_bool camera_hangs;

static bool camera(Printer *p, Arena *a, Str *jpeg, Err *err) {
    atomic_fetch_add(&shots, 1);
    while (atomic_load(&camera_hangs)) sleep_ms(10);
    *jpeg = str_dup(a, S("\xff\xd8 jpeg \xff\xd9"));
    return true;
}

static void give_camera(Shop *s) {
    static PrinterOps with_camera;
    Printer *p = (Printer *)s->printer;
    with_camera = *p->ops;
    with_camera.snapshot = camera;
    p->ops = &with_camera;
}

// ---- the logger
// ------------------------------------------------------------------------------------------------------

typedef struct Memory {
    Shop shop;
    WorldLog *world;
    PrintLog *log;
    PrintPhotos *photos;
    PrintLogger *logger;
} Memory;

static void memory_open(Memory *m) {
    *m = (Memory){};
    shop_open(&m->shop);
    m->world = world_new(path_join(m->shop.a, m->shop.dir, S("observations.jsonl")));
}

static void with_print_log(Memory *m) {
    Arena *a = m->shop.a;
    m->log = print_log_new(path_join(a, m->shop.dir, S("print-log.jsonl")), path_join(a, m->shop.dir, S("log")));
}

static void with_photos(Memory *m, int64_t every_ms) {
    with_print_log(m);
    give_camera(&m->shop);
    m->photos = print_photos_new(m->log, m->shop.printing, m->shop.devices, every_ms);
}

static void memory_start(Memory *m) {
    m->logger = print_logger_start(m->shop.events, m->world, m->shop.printing, m->shop.devices, m->log, m->photos);
}

static void memory_close(Memory *m) {
    print_logger_stop(m->logger);
    print_photos_free(m->photos);
    if (m->log) print_log_free(m->log);
    world_free(m->world);
    shop_close(&m->shop);
}

static size_t observations(Memory *m, Arena *a, ObservationList *out) {
    *out = (ObservationList){};
    Err err = {};
    return world_read(m->world, a, out, &err) ? out->len : 0;
}

static size_t observed(Memory *m) {
    Arena *a = arena_new();
    ObservationList all;
    size_t n = observations(m, a, &all);
    arena_free(a);
    return n;
}

static size_t logged(Memory *m, Arena *a, PrintLogEntryList *out) {
    *out = (PrintLogEntryList){};
    Err err = {};
    return print_log_read(m->log, a, out, &err) ? out->len : 0;
}

static size_t log_lines(Memory *m) {
    Arena *a = arena_new();
    PrintLogEntryList all;
    size_t n = logged(m, a, &all);
    arena_free(a);
    return n;
}

static void take_out(Shop *s, Str id) {
    PrintRequest removed;
    Err err = {};
    CHECK(print_remove_from_queue(s->printing, s->a, id, ACTOR_PERSON, &removed, &err));
}

TEST(prints_that_ran_are_recorded_and_queue_drops_are_not) {
    Memory m;
    memory_open(&m);
    Str egg = shop_file(&m.shop, "Egg"), hook = shop_file(&m.shop, "Hook"), dropped = shop_file(&m.shop, "Dropped");
    memory_start(&m);
    take_out(&m.shop, dropped);
    CHECK(shop_start(&m.shop, egg));
    shop_finish(&m.shop);
    CHECK(shop_start(&m.shop, hook));
    shop_fail(&m.shop, "nozzle clog");
    UNTIL(observed(&m) == 2);
    sleep_ms(100);
    Arena *a = arena_new();
    ObservationList all;
    CHECK_INT(observations(&m, a, &all), 2);
    if (all.len == 2) {
        CHECK_INT(all.items[0].by, BY_SERVER);
        CHECK_INT(all.items[0].kind, OBS_PRINT);
        CHECK_STR(all.items[0].project, STR_NONE);
        CHECK_STR(all.items[0].print_request_id, egg);
        CHECK_STR(all.items[0].text,
                  S("Printed \"Egg\" on cc2 (12 g PLA, ~30 min). How it turned out is not recorded yet."));
        CHECK_STR(all.items[1].text, S("Print FAILED: \"Hook\" on cc2 (12 g PLA, ~30 min): the printer reported an "
                                       "error: nozzle clog"));
    }
    arena_free(a);
    memory_close(&m);
}

TEST(a_stopped_print_says_so_and_a_long_line_is_cut) {
    Memory m;
    memory_open(&m);
    Buf title = {};
    for (int i = 0; i < 600; i++) buf_str(&title, S("é"));
    Str egg = shop_file(&m.shop, str_c(m.shop.a, buf_view(&title)));
    buf_free(&title);
    memory_start(&m);
    CHECK(shop_start(&m.shop, egg));
    PrintRequest cancelled;
    Err err = {};
    CHECK(print_cancel(m.shop.printing, m.shop.a, egg, ACTOR_PERSON, &cancelled, &err));
    UNTIL(observed(&m) == 1);
    Arena *a = arena_new();
    ObservationList all;
    if (observations(&m, a, &all) == 1) {
        CHECK(str_starts(all.items[0].text, S("Print stopped part-way: \"é")));
        CHECK(str_ends(all.items[0].text, S("é…")));
        CHECK_INT(utf8_count(all.items[0].text), 500);
    }
    arena_free(a);
    memory_close(&m);
}

TEST(a_print_that_ends_is_logged_with_its_metadata_when_the_log_is_on) {
    Memory m;
    memory_open(&m);
    with_print_log(&m);
    Str egg = shop_file(&m.shop, "Egg"), hook = shop_file(&m.shop, "Hook");
    memory_start(&m);
    CHECK(shop_start(&m.shop, egg));
    shop_finish(&m.shop);
    CHECK(shop_start(&m.shop, hook));
    shop_fail(&m.shop, "nozzle clog");
    UNTIL(log_lines(&m) == 2);
    Arena *a = arena_new();
    PrintLogEntryList lines;
    CHECK_INT(logged(&m, a, &lines), 2);
    if (lines.len == 2) {
        const PrintRecord *done = &lines.items[0].print, *failed = &lines.items[1].print;
        CHECK_INT(lines.items[0].kind, LOG_PRINT);
        CHECK_STR(done->request_id, egg);
        CHECK_STR(done->title, S("Egg"));
        CHECK_INT(done->outcome, OUTCOME_DONE);
        CHECK_STR(done->reason, STR_NONE);
        CHECK_STR(done->printer.device_id, S("cc2"));
        CHECK_STR(done->printer.name, S("Centauri Carbon 2"));
        CHECK_STR(done->printer.model, S("Fake Printer"));
        CHECK_STR(done->filament.material, S("PLA"));
        CHECK_STR(done->filament.spool_id, STR_NONE);
        CHECK_STR(done->filament.color, STR_NONE);
        CHECK_STR(done->preset.family, S("fake"));
        CHECK_INT(done->settings_changed.len, 0);
        CHECK(done->weight_g == 12.5F);
        CHECK_INT(done->print_time_s.estimated, 1800);
        CHECK_INT(failed->outcome, OUTCOME_FAILED);
        CHECK(str_has(failed->reason, S("nozzle clog")));
    }
    arena_free(a);
    memory_close(&m);
}

TEST(the_spool_of_a_print_is_named_on_its_line) {
    Memory m;
    memory_open(&m);
    with_print_log(&m);
    AddSpool n = {.material = S("PLA"), .color = S("red"), .brand = S("Acme"), .initial_g = 1000};
    Spool spool;
    Err err = {};
    CHECK(print_add_spool(m.shop.printing, m.shop.a, &n, &spool, &err));
    CHECK(print_load_spool(m.shop.printing, m.shop.a, spool.id, S("cc2"), &err));
    Str egg = shop_file_with(&m.shop, "Egg", spool.id);
    memory_start(&m);
    CHECK(shop_start(&m.shop, egg));
    shop_finish(&m.shop);
    UNTIL(log_lines(&m) == 1);
    Arena *a = arena_new();
    PrintLogEntryList lines;
    if (logged(&m, a, &lines) == 1) {
        const PrintRecord *p = &lines.items[0].print;
        CHECK_STR(p->filament.color, S("red"));
        CHECK_STR(p->filament.brand, S("Acme"));
        CHECK_STR(p->filament.spool_id, spool.id);
        CHECK(p->filament.diameter_mm.has && p->filament.diameter_mm.v == 1.75F);
        CHECK(p->used_g.has && p->used_g.v == 12.5F);
    }
    arena_free(a);
    memory_close(&m);
}

TEST(the_filament_a_stopped_print_used_reaches_its_line_and_no_other) {
    Memory m;
    memory_open(&m);
    with_print_log(&m);
    Str hook = shop_file(&m.shop, "Hook"), egg = shop_file(&m.shop, "Egg");
    memory_start(&m);
    Event moved = {
        .type = EVENT_PRINT_REQUEST_MOVED,
        .print_request_moved = {
            .request_id = hook, .to = PRINT_CANCELLED, .reason = S("stopped on the printer"), .by = ACTOR_SYSTEM}};
    Event events[3] = {{.type = EVENT_PRINT_FILAMENT_USED,
                        .print_filament_used = {{.request_id = hook,
                                                 .device_id = S("cc2"),
                                                 .spool_id = STR_NONE,
                                                 .basis = BASIS_LAYER,
                                                 .grams = {true, 4.5F}}}},
                       moved,
                       moved};
    events[2].print_request_moved.request_id = egg;
    Err err = {};
    CHECK(events_append(m.shop.a, m.shop.events, (StreamId){STREAM_PRINT_REQUEST, hook}, events, 3, nullptr, &err));
    UNTIL(log_lines(&m) == 2);
    Arena *a = arena_new();
    PrintLogEntryList lines;
    if (logged(&m, a, &lines) == 2) {
        CHECK(lines.items[0].print.used_g.has && lines.items[0].print.used_g.v == 4.5F);
        CHECK(!lines.items[1].print.used_g.has);
    }
    arena_free(a);
    memory_close(&m);
}

TEST(nothing_is_written_to_the_print_log_when_it_is_off) {
    Memory m;
    memory_open(&m);
    Str egg = shop_file(&m.shop, "Egg");
    memory_start(&m);
    CHECK(shop_start(&m.shop, egg));
    shop_finish(&m.shop);
    UNTIL(observed(&m) == 1);
    CHECK(!file_exists(path_join(m.shop.a, m.shop.dir, S("print-log.jsonl"))));
    memory_close(&m);
}

// ---- photos
// ----------------------------------------------------------------------------------------------------------

// How many photos the print has; -1 when it has no folder. `after` is set when the one after the print is there.
static int photos_of(Memory *m, Str id, bool *after) {
    Arena *a = arena_new();
    if (after) *after = false;
    int n = -1;
    Str dir = print_log_photos_dir(m->log, a, id);
    StrList names = {};
    Err err = {};
    if (str_is_some(dir) && list_dir(a, dir, &names, &err)) {
        n = (int)names.len;
        list_for(const Str, name, &names) if (after && str_eq(*name, S(AFTER_PRINT_PHOTO))) *after = true;
    }
    arena_free(a);
    return n;
}

static void throw_photos_away(Memory *m, Str id) {
    Arena *a = arena_new();
    Str dir = print_log_photos_dir(m->log, a, id);
    StrList names = {};
    Err err = {};
    if (str_is_some(dir) && list_dir(a, dir, &names, &err))
        list_for(const Str, name, &names) remove_tree(a, path_join(a, dir, *name), &err);
    arena_free(a);
}

static bool has_after(Memory *m, Str id) {
    bool after;
    photos_of(m, id, &after);
    return after;
}

TEST(a_print_is_photographed_while_it_runs_and_once_after_it) {
    Memory m;
    memory_open(&m);
    with_photos(&m, 20);
    Str egg = shop_file(&m.shop, "Egg");
    memory_start(&m);
    sleep_ms(50);
    CHECK_INT(photos_of(&m, egg, nullptr), -1); // no photos while it waits
    CHECK(shop_start(&m.shop, egg));
    UNTIL(photos_of(&m, egg, nullptr) > 0);
    CHECK(!has_after(&m, egg));
    shop_finish(&m.shop);
    UNTIL(has_after(&m, egg));
    sleep_ms(50); // let a photo that was already being taken land, then nothing more may come
    throw_photos_away(&m, egg);
    sleep_ms(200);
    CHECK_INT(photos_of(&m, egg, nullptr), 0);
    memory_close(&m);
}

TEST(the_photos_stop_even_when_the_end_of_the_print_is_not_heard) {
    Memory m;
    memory_open(&m);
    with_photos(&m, 20);
    Str egg = shop_file(&m.shop, "Egg");
    CHECK(shop_start(&m.shop, egg));
    PrintRequest r;
    Err err = {};
    CHECK(print_get(m.shop.printing, m.shop.a, egg, &r, &err));
    print_photos_start(m.photos, &r);
    UNTIL(photos_of(&m, egg, nullptr) > 0);
    PrintRequest cancelled;
    CHECK(print_cancel(m.shop.printing, m.shop.a, egg, ACTOR_PERSON, &cancelled, &err));
    sleep_ms(50);
    throw_photos_away(&m, egg);
    sleep_ms(200);
    CHECK_INT(photos_of(&m, egg, nullptr), 0);
    memory_close(&m);
}

TEST(with_no_interval_there_is_only_the_photo_after_the_print) {
    Memory m;
    memory_open(&m);
    with_photos(&m, 0);
    Str egg = shop_file(&m.shop, "Egg");
    memory_start(&m);
    CHECK(shop_start(&m.shop, egg));
    shop_finish(&m.shop);
    UNTIL(has_after(&m, egg));
    CHECK_INT(photos_of(&m, egg, nullptr), 1);
    memory_close(&m);
}

TEST(a_print_that_was_running_before_a_restart_is_picked_up) {
    Memory m;
    memory_open(&m);
    with_photos(&m, 20);
    Str egg = shop_file(&m.shop, "Egg"), waiting = shop_file(&m.shop, "Waiting");
    CHECK(shop_start(&m.shop, egg));
    memory_start(&m);
    UNTIL(photos_of(&m, egg, nullptr) > 0);
    CHECK_INT(photos_of(&m, waiting, nullptr), -1);
    memory_close(&m);
}

TEST(a_camera_that_does_not_answer_delays_nothing_else) {
    Memory m;
    memory_open(&m);
    with_photos(&m, 20);
    Str egg = shop_file(&m.shop, "Egg"), hook = shop_file(&m.shop, "Hook");
    atomic_store(&camera_hangs, true);
    atomic_store(&shots, 0);
    memory_start(&m);
    CHECK(shop_start(&m.shop, egg));
    UNTIL(atomic_load(&shots) > 0);
    shop_finish(&m.shop);
    CHECK(shop_start(&m.shop, hook));
    shop_finish(&m.shop);
    UNTIL(observed(&m) == 2);
    UNTIL(log_lines(&m) == 2);
    int64_t began = mono_ms();
    print_logger_stop(m.logger);
    print_photos_free(m.photos);
    CHECK(mono_ms() - began < 5000);
    m.logger = nullptr;
    m.photos = nullptr;
    atomic_store(&camera_hangs, false); // the threads left behind end without writing
    sleep_ms(100);
    CHECK(!has_after(&m, egg));
    memory_close(&m);
}

TEST_MAIN
