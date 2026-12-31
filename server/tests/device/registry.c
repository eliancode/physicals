// The registry and reconnect scenarios of tests/golden/device/registry.json, with a driver that follows a script.
#include "support.h"

typedef struct Scripted {
    Driver base;
    bool profile;
} Scripted;

// What the drivers were asked, in order. Guarded by script_mutex.
static Mutex script_mutex = MUTEX_INIT;
typedef struct Attempt {
    Str driver, device, name, config;
    int64_t at;
} Attempt;
static Arena *script_arena;
static LIST(Attempt) attempts;
static size_t attempts_ended;

// Sleeps as long as the golden's step did, or, while the script is not yet as far as it was then, until it is.
static void sleep_step(const Json *scenario, const Json *step) {
    const Json *golden = json_get(scenario, "connect_attempts");
    const Json *outcomes = json_path(json_at(json_get(scenario, "steps"), 0), "do.load.0.config.outcomes");
    int64_t until = 0, ms = 0;
    json_i64(json_get(step, "t_ms"), &until);
    json_i64(json_path(step, "do.ms"), &ms);
    size_t started = 0, ended = 0;
    for (size_t i = 0; i < json_len(golden); i++) {
        int64_t at = 0, takes = 0;
        json_i64(json_get(json_at(golden, i), "t_ms"), &at);
        json_i64(json_get(json_at(outcomes, i), "takes_ms"), &takes);
        started += at <= until;
        ended += at + takes <= until;
    }
    bool there = false;
    for (int64_t began = mono_ms(), waited = 0; !there && waited <= ms + 15000; waited = mono_ms() - began) {
        lock(&script_mutex);
        there = attempts.len >= started && attempts_ended >= ended;
        unlock(&script_mutex);
        if (there && !waited)
            sleep_ms(ms);
        else
            sleep_ms(there ? 10 : 2); // the outcome is known a moment after the attempt
    }
}

static Printer *scripted_connect(Driver *d, Arena *a, DeviceId id, Str name, const Json *config, Err *err) {
    lock(&script_mutex);
    size_t n = 0;
    list_for(Attempt, it, &attempts) n += str_eq(it->device, id) && str_eq(it->driver, d->id);
    Attempt attempt = {d->id, str_dup(script_arena, id), str_dup(script_arena, name),
                       str_dup(script_arena, json_text(a, config)), mono_ms()};
    list_push(script_arena, &attempts, attempt);
    unlock(&script_mutex);
    const Json *outcomes = json_get(config, "outcomes");
    const Json *o = json_at(outcomes, n);
    if (!o && json_len(outcomes)) o = json_at(outcomes, json_len(outcomes) - 1);
    uint64_t takes = 0;
    json_u64(json_get(o, "takes_ms"), &takes);
    sleep_ms((int64_t)takes);
    lock(&script_mutex);
    attempts_ended++;
    unlock(&script_mutex);
    Str message = json_str(json_get(o, "message"));
    if (!str_is_some(message)) message = S("m");
    Str error = json_str(json_get(o, "error"));
    static const char *const kinds[] = {"other", "unreachable", "refused", "unsupported"};
    for (int k = 0; k < (int)COUNT_OF(kinds); k++)
        if (str_eq(error, str_from(kinds[k]))) {
            fail(a, err, k, "%.*s", STR_ARG(message));
            return nullptr;
        }
    FakeConfig fake = fake_config_default();
    Str model = json_str(json_get(config, "model"));
    if (str_is_some(model)) fake.model = model;
    return (Printer *)fake_printer_new(id, name, &fake);
}

static bool scripted_profile(Driver *d, Arena *a, PrinterProfile *out) {
    if (!((Scripted *)d)->profile) return false;
    static Str materials[] = {{"PLA", 3}};
    *out = (PrinterProfile){.bed_mm = {1, 2, 3},
                            .nozzle_mm = 0.4f,
                            .preset_family = S("static"),
                            .materials = {materials, 1, 1},
                            .time_lapse = true};
    return true;
}

static void scripted_free(Driver *d) { free(d); }

static Devices *registry(Arena *a, const Json *scenario) {
    uint64_t retry = 0;
    json_u64(json_get(scenario, "retry_interval_ms"), &retry);
    Devices *d = devices_new(retry == DEFAULT_RETRY_MS ? 0 : (int64_t)retry);
    for (int i = 0; i < 2; i++) {
        Scripted *s = xmalloc(sizeof *s);
        s->profile = i == 1;
        s->base = (Driver){.id = i ? S("scripted-profile") : S("scripted"),
                           .connect = scripted_connect,
                           .static_profile = scripted_profile,
                           .free = scripted_free};
        devices_add_driver(d, &s->base);
    }
    StrList ids;
    devices_driver_ids(d, a, &ids);
    Json list = json_arr();
    list_for(Str, id, &ids) json_push(a, &list, json_from_str(*id));
    CHECK_JSON(&list, json_get(scenario, "driver_ids"));
    return d;
}

static Json infos(Arena *a, Devices *d) {
    PrinterRefs refs;
    devices_list(d, a, &refs);
    Json out = json_arr();
    list_for(Printer *, p, &refs) json_push(a, &out, as_golden(a, &T_DEVICE_INFO, &(*p)->info));
    printer_refs_free(&refs);
    return out;
}

static void load(Arena *a, Devices *d, const Json *list, const Json *want) {
    DeviceConfigList configs = {};
    for (size_t i = 0; i < json_len(list); i++) {
        const Json *c = json_at(list, i), *config = json_get(c, "config");
        DeviceConfig device = {.id = json_str(json_get(c, "id")),
                               .name = json_str(json_get(c, "name")),
                               .driver = json_str(json_get(c, "driver")),
                               .config = config ? *config : json_null()};
        list_push(a, &configs, device);
    }
    LoadReport report;
    devices_load(d, a, &configs, &report);
    Json online = json_arr();
    list_for(DeviceInfo, i, &report.online) json_push(a, &online, as_golden(a, &T_DEVICE_INFO, i));
    CHECK_JSON(&online, json_get(want, "online"));
    // The report's maps are sorted by id; the golden lists the order of the config.
    const Json *offline = json_get(want, "offline"), *rejected = json_get(want, "rejected");
    CHECK_INT(report.offline.len, json_len(offline));
    for (size_t i = 0; i < json_len(offline); i++)
        CHECK_STR(strmap_get(&report.offline, json_str(json_at(json_at(offline, i), 0))),
                  json_str(json_at(json_at(offline, i), 1)));
    CHECK_INT(report.rejected.len, json_len(rejected));
    for (size_t i = 0; i < json_len(rejected); i++)
        CHECK_STR(strmap_get(&report.rejected, json_str(json_get(json_at(rejected, i), "id"))),
                  json_str(json_path(json_at(rejected, i), "error.text")));
}

static void run_once(const char *name) {
    Arena *a = arena_new();
    lock(&script_mutex);
    arena_free(script_arena);
    script_arena = arena_new();
    memset(&attempts, 0, sizeof attempts);
    attempts_ended = 0;
    unlock(&script_mutex);
    Json all;
    parse_golden(a, "device/registry.json", &all);
    const Json *scenario = json_get(&all, name);
    Devices *d = registry(a, scenario);
    const Json *steps = json_get(scenario, "steps");
    Sub *sub = nullptr;
    bool wants_events = json_len(json_get(scenario, "status_events")) > 0;
    Str new_id = STR_NONE;
    FakePrinter *real = nullptr;
    for (size_t i = 0; i < json_len(steps); i++) {
        const Json *step = json_at(steps, i), *action = json_get(step, "do"), *want = json_get(step, "result");
        static char context[96];
        snprintf(context, sizeof context, "%s step %zu", name, i);
        test_context = context;
        if (json_get(action, "load")) {
            load(a, d, json_get(action, "load"), want);
            if (wants_events) {
                Printer *p = devices_get(d, S("dev_a"));
                sub = topic_subscribe(p->updates);
                printer_unref(p);
            }
        } else if (json_get(action, "remove_device")) {
            CHECK_INT(devices_remove(d, json_str(json_get(action, "remove_device"))), json_bool(want, false));
        } else if (json_get(action, "add_device_with_id") || json_get(action, "add_device")) {
            const Json *add = json_get(action, "add_device_with_id");
            bool fresh = !add;
            if (fresh) add = json_get(action, "add_device");
            DeviceInfo info;
            Err err = {};
            bool ok = devices_add_device(d, a, fresh ? STR_NONE : json_str(json_get(add, "id")),
                                         json_str(json_get(add, "driver")), json_str(json_get(add, "name")),
                                         json_get(add, "config"), &info, &err);
            if (fresh) {
                REQUIRE(ok);
                CHECK_INT(info.id.len, 36);
                CHECK(str_starts(info.id, S("dev_")));
                new_id = info.id;
                continue;
            }
            Json got = outcome_golden(a, ok, &err);
            if (ok) {
                got = json_obj();
                json_set(a, &got, "info", as_golden(a, &T_DEVICE_INFO, &info));
            }
            CHECK_JSON(&got, want);
        } else if (action->type == J_STR) { // "the fake printer ticks 3 times"
            Printer *p = devices_get(d, S("dev_a"));
            real = (FakePrinter *)p;
            fake_advance(real, 3);
            printer_unref(p);
        } else {
            Str device = json_str(json_get(action, "device"));
            if (str_eq(json_str(json_get(action, "op")), S("sleep"))) {
                sleep_step(scenario, step);
                continue;
            }
            Printer *p = devices_get(d, device);
            Json got = p ? apply_op(a, p, action) : json_lit("no such device");
            printer_unref(p);
            CHECK_JSON(&got, want);
        }
    }
    test_context = name;
    Json end = infos(a, d);
    if (str_is_some(new_id)) end = replace_all(a, &end, new_id, S("{NEW_ID}"));
    CHECK_JSON(&end, json_get(scenario, "devices_at_end"));

    Json events = sub ? drain(a, sub) : json_arr();
    Json want_events = json_arr();
    const Json *list = json_get(scenario, "status_events");
    for (size_t i = 0; i < json_len(list); i++) json_push(a, &want_events, *json_path(json_at(list, i), "status"));
    CHECK_JSON(&events, &want_events);
    sub_free(sub);
    int64_t began = mono_ms();
    devices_free(d);
    CHECK(mono_ms() - began < 1000);

    // The golden lists the attempts per driver; each retry waits the interval after the one before it ended.
    const Json *wanted = json_get(scenario, "connect_attempts");
    Json got = json_arr();
    LIST(int64_t) times = {};
    static const char *const drivers[] = {"scripted", "scripted-profile"};
    for (int k = 0; k < 2; k++) list_for(Attempt, it, &attempts) {
            if (!str_eq(it->driver, str_from(drivers[k]))) continue;
            Json e = json_obj(), config;
            Err err = {};
            json_parse(a, it->config, &config, &err);
            json_set(a, &e, "device", json_from_str(str_eq(it->device, new_id) ? S("{NEW_ID}") : it->device));
            json_set(a, &e, "name", json_from_str(it->name));
            json_set(a, &e, "config", config);
            json_push(a, &got, e);
            list_push(a, &times, it->at);
        }
    Json expected = json_arr();
    for (size_t i = 0; i < json_len(wanted); i++) {
        Json e = json_copy(a, json_at(wanted, i));
        json_remove(&e, "t_ms");
        json_push(a, &expected, e);
    }
    bool removal = strcmp(name, "remove_stops_retries") == 0;
    if (removal) { // how many fit before the removal depends on the machine's load
        CHECK(json_len(&got) >= 3 && json_len(&got) <= json_len(&expected) + 1);
        while (json_len(&got) > json_len(&expected)) got.arr.len--;
        while (json_len(&expected) > json_len(&got)) expected.arr.len--;
    }
    CHECK_JSON(&got, &expected);
    for (size_t i = 1; i < times.len && i < json_len(wanted); i++) {
        int64_t at = 0, before = 0;
        json_i64(json_get(json_at(wanted, i), "t_ms"), &at);
        json_i64(json_get(json_at(wanted, i - 1), "t_ms"), &before);
        if (!str_eq(json_str(json_get(json_at(wanted, i), "device")),
                    json_str(json_get(json_at(wanted, i - 1), "device"))) ||
            at - before < 40)
            continue;
        int64_t gap = times.items[i] - times.items[i - 1];
        if (gap < at - before - 10 || gap > at - before + 500)
            CHECK_FAILED("attempt %zu came after %lld ms, the golden %lld", i + 1, (long long)gap,
                         (long long)(at - before));
    }
    arena_free(a);
}

// The recorded waits are tens of milliseconds long, which a busy computer can oversleep. Then it gets a second try.
static void run(const char *name) {
    int before = test_failures;
    run_once(name);
    if (test_failures == before) return;
    printf("%s: once more\n", name);
    test_failures = before;
    run_once(name);
}

TEST(load) { run("load"); }
TEST(retry_until_connected) { run("retry_until_connected"); }
TEST(remove_stops_retries) { run("remove_stops_retries"); }
TEST(add_device) { run("add_device"); }
TEST(default_interval) { run("default_interval"); } // 31 s

TEST_MAIN
