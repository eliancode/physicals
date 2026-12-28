// The fake printer and its driver against tests/golden/device/fake_printer.json, and what only the C tests use.
#include "support.h"

static FakeConfig config_from(Arena *a, const Json *json) {
    FakeConfig c = fake_config_default();
    uint64_t n;
    if (json_u64(json_get(json, "prepare_ticks"), &n)) c.prepare_ticks = (uint32_t)n;
    if (json_u64(json_get(json, "print_ticks"), &n)) c.print_ticks = (uint32_t)n;
    if (json_u64(json_get(json, "total_layers"), &n)) c.total_layers = (uint32_t)n;
    if (json_u64(json_get(json, "seconds_per_tick"), &n)) c.seconds_per_tick = (uint32_t)n;
    return c;
}

static FakeOp op_named(Str name) {
    static const char *const names[] = {"status", "upload", "start", "pause", "resume", "stop", "snapshot"};
    for (int i = 0; i < (int)COUNT_OF(names); i++)
        if (str_eq(name, str_from(names[i]))) return (FakeOp)i;
    die("unknown fake op");
}

static Json strings(Arena *a, const StrList *l) {
    Json out = json_arr();
    list_for(Str, s, l) json_push(a, &out, json_from_str(*s));
    return out;
}

TEST(golden_runs) {
    Arena *a = arena_new();
    Json golden_json;
    parse_golden(a, "device/fake_printer.json", &golden_json);
    const Json *runs = json_get(&golden_json, "runs");
    REQUIRE(json_len(runs) == 5);
    for (size_t r = 0; r < runs->obj.len; r++) {
        const Json *run = &runs->obj.fields[r].value;
        FakeConfig config = config_from(a, json_get(run, "config"));
        FakePrinter *fake = fake_printer_new(S("dev_t"), S("T"), &config);
        Printer *p = (Printer *)fake;
        Sub *sub = topic_subscribe(p->updates);
        Json info = json_obj();
        json_set(a, &info, "op", json_lit("info"));
        Json shown = apply_op(a, p, &info);
        CHECK_JSON(json_get(&shown, "info"), json_get(run, "info"));
        CHECK_JSON(json_get(&shown, "profile"), json_get(run, "profile"));
        const Json *steps = json_get(run, "steps");
        for (size_t i = 0; i < json_len(steps); i++) {
            const Json *step = json_at(steps, i), *op = json_get(step, "do");
            static char context[96];
            snprintf(context, sizeof context, "%.*s step %zu", STR_ARG(runs->obj.fields[r].key), i);
            test_context = context;
            Str name = json_str(json_get(op, "op"));
            uint64_t n = 0;
            json_u64(json_get(op, "n"), &n);
            Json result = json_null();
            if (str_eq(name, S("advance"))) {
                fake_advance(fake, (uint32_t)n);
            } else if (str_eq(name, S("run_to_completion"))) {
                result = json_from_u64(fake_run_to_end(fake, (uint32_t)n));
            } else if (str_eq(name, S("fail"))) {
                fake_fail(fake, json_str(json_get(op, "message")));
            } else if (str_eq(name, S("set_state"))) {
                int state = 0;
                CHECK(enum_value(&T_PRINTER_STATE, json_str(json_get(op, "state")), &state));
                fake_set_state(fake, (PrinterState)state);
            } else if (str_eq(name, S("inject_error"))) {
                fake_inject_error(fake, op_named(json_str(json_get(op, "on"))), DEVICE_OTHER, S("injected"));
            } else {
                result = apply_op(a, p, op);
            }
            CHECK_JSON(&result, json_get(step, "result"));
            Json seen = drain(a, sub);
            CHECK_JSON(&seen, json_get(step, "broadcasts"));
            DeviceStatus now;
            fake_status(fake, a, &now);
            Json after = status_golden(a, &now);
            CHECK_JSON(&after, json_get(step, "status_after"));
        }
        StrList list;
        fake_commands(fake, a, &list);
        Json commands = strings(a, &list);
        CHECK_JSON(&commands, json_get(run, "commands"));
        fake_uploaded(fake, a, &list);
        Json uploaded = strings(a, &list);
        CHECK_JSON(&uploaded, json_get(run, "uploaded_files"));
        sub_free(sub);
        printer_unref(p);
    }
    arena_free(a);
}

static Json connected(Arena *a, const Json *config) {
    Driver *driver = fake_driver_new();
    Err err = {};
    Printer *p = driver->connect(driver, a, S("dev_a"), S("A"), config, &err);
    Json out;
    if (p) {
        Json info = json_obj();
        json_set(a, &info, "op", json_lit("info"));
        out = apply_op(a, p, &info);
    } else {
        out = outcome_golden(a, false, &err);
    }
    printer_unref(p);
    driver->free(driver);
    return out;
}

TEST(driver_connect) {
    Arena *a = arena_new();
    Json golden_json;
    parse_golden(a, "device/fake_printer.json", &golden_json);
    const Json *cases = json_get(&golden_json, "driver_connect");
    CHECK(json_len(cases) >= 7);
    for (size_t i = 0; i < json_len(cases); i++) {
        const Json *c = json_at(cases, i);
        Json got = connected(a, json_get(c, "config"));
        CHECK_JSON(&got, json_get(c, "result"));
    }
    Json off = json_const(a, "{\"unreachable\":true}");
    Json got = connected(a, &off);
    CHECK_JSON(&got, json_get(&golden_json, "driver_switched_off"));
    arena_free(a);
}

typedef struct Held {
    Printer *printer;
    Cancel *cancel;
    bool ok;
    Err err;
    Arena *arena;
} Held;

static void held_upload(void *arg) {
    Held *h = arg;
    h->ok = printer_upload(h->printer, h->arena, S("h.gcode"), S("G28"), h->cancel, &h->err);
}

TEST(held_uploads_and_inspection) {
    Arena *a = arena_new();
    FakePrinter *fake = fake_printer_new(S("dev_h"), S("H"), nullptr);
    Printer *p = (Printer *)fake;
    fake_hold_uploads(fake, true);
    Held one = {.printer = p, .arena = arena_new()}, two = {.printer = p, .arena = arena_new(), .cancel = cancel_new()};
    Thread *t1 = thread_start("u1", held_upload, &one);
    Thread *t2 = thread_start("u2", held_upload, &two);
    while (fake_uploads_entered(fake) < 2) sleep_ms(1);
    CHECK(!str_is_some(fake_file(fake, a, S("h.gcode"))));
    cancel_fire(two.cancel);
    thread_join(t2);
    CHECK(!two.ok);
    fake_hold_uploads(fake, false);
    thread_join(t1);
    CHECK(one.ok);
    CHECK_STR(fake_file(fake, a, S("h.gcode")), S("G28"));

    Err err = {};
    CHECK(printer_start(p, a, S("h.gcode"), (StartOptions){.level_bed = true}, &err));
    FakeStartList starts;
    fake_starts(fake, a, &starts);
    REQUIRE(starts.len == 1);
    CHECK_STR(starts.items[0].file, S("h.gcode"));
    CHECK(starts.items[0].level_bed);

    Sub *sub = topic_subscribe(p->updates);
    DeviceStatus exact = {.device_id = S("dev_h"), .state = PRINTER_PAUSED, .ts = 1234, .message = S("as given")};
    fake_set_status(fake, &exact);
    Msg *m = nullptr;
    REQUIRE(sub_recv(sub, 0, &m, nullptr) == SUB_OK);
    const DeviceStatus *got = msg_data(m);
    CHECK_INT(got->ts, 1234);
    CHECK_STR(got->message, S("as given"));
    msg_unref(m);

    fake_inject_error(fake, FAKE_SNAPSHOT, DEVICE_REFUSED, S("lens cap"));
    Str jpeg;
    CHECK(!printer_snapshot(p, a, &jpeg, &err));
    CHECK_STR(device_error_text(a, &err), S("device refused: lens cap"));
    sub_free(sub);
    printer_unref(p);
    cancel_unref(two.cancel);
    arena_free(one.arena);
    arena_free(two.arena);
    arena_free(a);
}

TEST(ticks_by_itself) {
    Arena *a = arena_new();
    FakeConfig config = fake_config_default();
    config.prepare_ticks = 1;
    config.print_ticks = 2;
    config.auto_tick_ms = 5;
    FakePrinter *fake = fake_printer_new(S("dev_t"), S("T"), &config);
    Printer *p = (Printer *)fake;
    Sub *sub = topic_subscribe(p->updates);
    Err err = {};
    CHECK(printer_upload(p, a, S("p.gcode"), S("G28"), nullptr, &err));
    CHECK(printer_start(p, a, S("p.gcode"), (StartOptions){}, &err));
    bool finished = false;
    Msg *m = nullptr;
    while (!finished && sub_recv(sub, 5000, &m, nullptr) == SUB_OK) {
        finished = ((const DeviceStatus *)msg_data(m))->state == PRINTER_FINISHED;
        msg_unref(m);
    }
    CHECK(finished);
    sub_free(sub);
    printer_unref(p);
    arena_free(a);
}

TEST_MAIN
