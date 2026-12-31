// The plugin scenarios of tests/golden/device/plugin, each in a process of its own, several at once.
#include "support.h"
#include <math.h>
#include <unistd.h>

#define AT_ONCE 6

// Two ways of noticing that a plugin is gone race each other in Rust too (README: accept either).
static Json settled(Arena *a, const Json *v) {
    Json out = replace_all(a, v, S("cannot write to plugin: Broken pipe (os error 32)"), S("plugin closed its output"));
    out = replace_all(a, &out, S("plugin process exited"), S("plugin closed its output"));
    return replace_all(a, &out, S(" (restarting)"), S(""));
}

typedef struct Both {
    Arena *arena;
    Printer *printer;
    const Json *op;
    Json result;
} Both;

static void second(void *arg) {
    Both *b = arg;
    sleep_ms(100);
    b->result = apply_op(b->arena, b->printer, b->op);
}

static void shorten_message(Arena *a, Json *result) {
    const Json *status = json_get(result, "status");
    Str m = json_str(json_get(status, "message"));
    if (str_is_some(m) && m.len > 200)
        json_set(a, (Json *)status, "message", json_from_str(str_fmt(a, "%zu characters", m.len)));
}

static void make_config(Arena *a, const Json *golden_json, Str dir, PluginConfig *c) {
    *c = plugin_config_default();
    c->id = S("mock");
    Str plugin_py = path_real(a, golden(a, "device/plugin.py"));
    Str log = path_join(a, dir, S("log"));
    list_push(a, &c->command, S("python3"));
    list_push(a, &c->command, S("-IS")); // without the packages of this computer, which only make it start later
    list_push(a, &c->command, plugin_py);
    list_push(a, &c->command, log);
    const Json *args = json_get(golden_json, "plugin_args");
    for (size_t i = 0; i < json_len(args); i++) list_push(a, &c->command, json_str(json_at(args, i)));
    const Json *set = json_get(golden_json, "plugin_config");
    uint64_t n;
    if (json_u64(json_get(set, "call_timeout_ms"), &n)) c->call_timeout_ms = n;
    if (json_u64(json_get(set, "upload_timeout_ms"), &n)) c->upload_timeout_ms = n;
    if (json_u64(json_get(set, "restart_backoff_ms"), &n)) c->restart_backoff_ms = n;
    if (json_u64(json_get(set, "restart_backoff_max_ms"), &n)) c->restart_backoff_max_ms = n;
    if (json_u64(json_get(set, "inline_upload_max_bytes"), &n)) c->inline_upload_max_bytes = n;
    const Json *env = json_get(set, "env");
    for (size_t i = 0; i < json_len(env); i++)
        strmap_set(a, &c->env, env->obj.fields[i].key, json_str(&env->obj.fields[i].value));
    Str wd = json_str(json_get(set, "working_dir"));
    if (str_is_some(wd)) c->working_dir = str_eq(wd, S("{WORKDIR}")) ? path_join(a, dir, S("workdir")) : wd;
    const Json *command = json_get(set, "command");
    if (command) {
        c->command = (StrList){};
        for (size_t i = 0; i < json_len(command); i++) list_push(a, &c->command, json_str(json_at(command, i)));
    }
}

typedef struct Line {
    int process;
    Json entry;
    double t;
} Line;
typedef LIST(Line) LineList;
typedef struct Started {
    long long pid;
    double t; // when it said so
} Started;
typedef LIST(Started) Pids;

static void read_log(Arena *a, Str dir, Pids *pids, LineList *lines) {
    Str text = S("");
    Err err = {};
    file_read(a, path_join(a, dir, S("log")), SIZE_MAX, &text, &err);
    *pids = (Pids){};
    *lines = (LineList){};
    Str rest = text, line;
    while (str_next_line(&rest, &line)) {
        Json v;
        if (!json_parse(a, line, &v, &err)) continue;
        long long pid = 0;
        double t = 0;
        json_i64(json_get(&v, "pid"), (int64_t *)&pid);
        json_f64(json_get(&v, "t"), &t);
        if (str_eq(json_str(json_get(&v, "ev")), S("start"))) list_push(a, pids, (Started){pid, t});
        int process = 0;
        for (size_t i = 0; i < pids->len; i++)
            if (pids->items[i].pid == pid) process = (int)i + 1;
        list_push(a, lines, (Line){process, v, t});
    }
}

static bool alive(Started p) {
    uint64_t start;
    if (!proc_alive((uint32_t)p.pid, &start)) return false;
#ifdef _WIN32 // which soon gives the number to another process: that one started later, by the clock since 1601
    if ((double)start / 1e7 - 11644473600.0 > p.t + 0.02) return false;
#endif
    return true;
}

// What the driver wrote to one process, in order.
static Json written(Arena *a, const Json *wire, int process) {
    Json out = json_arr();
    for (size_t i = 0; i < json_len(wire); i++) {
        const Json *l = json_at(wire, i);
        int64_t p = 0;
        json_i64(json_get(l, "process"), &p);
        if (p != process || !str_eq(json_str(json_get(l, "ev")), S("in"))) continue;
        Json item = json_obj();
        const char *const keys[] = {"line", "len", "starts", "hex"};
        for (size_t k = 0; k < COUNT_OF(keys); k++)
            if (json_get(l, keys[k])) json_set(a, &item, keys[k], *json_get(l, keys[k]));
        json_push(a, &out, item);
    }
    return out;
}

static size_t log_lines(Arena *a, Str dir) {
    Pids pids;
    LineList lines;
    read_log(a, dir, &pids, &lines);
    return lines.len;
}

static void run_scenario(const char *file) {
    Arena *a = arena_new();
    static char context[128];
    snprintf(context, sizeof context, "%s", file);
    test_context = context;
    Json want;
    parse_golden(a, str_c(a, str_fmt(a, "device/plugin/%s", file)), &want);

    Str dir = temp_dir(a, "physical-device-test-");
    Err err = {};
    Str uploads = path_join(a, dir, S("tmp"));
    make_dirs(a, uploads, 0700, &err);
    make_dirs(a, path_join(a, dir, S("workdir")), 0700, &err);
    file_write(a, path_join(a, dir, S("log")), S(""), 0600, &err);
    setenv("TMPDIR", str_c(a, uploads), 1);

    PluginConfig config;
    make_config(a, &want, dir, &config);
    Devices *devices = devices_new(0);
    Json steps = json_arr();
    Sub *sub = nullptr;
    Json events = json_arr();
    Printer *printer = nullptr;
    int64_t took_connect = mono_ms();
    DeviceInfo info;
    bool connected = devices_add_plugin(devices, a, &config, &err) &&
                     devices_add_device(devices, a, S("dev_p"), S("mock"), S("Plugin printer"),
                                        json_get(&want, "device_config"), &info, &err);
    took_connect = mono_ms() - took_connect;
    Json first = json_obj();
    json_set(a, &first, "result", outcome_golden(a, connected, &err));
    json_set(a, &first, "took", json_from_i64(took_connect));
    json_push(a, &steps, first);
    const Json *want_steps = json_get(&want, "steps");
    if (connected) {
        printer = devices_get(devices, S("dev_p"));
        sub = topic_subscribe(printer->updates);
        for (size_t i = 1; i < json_len(want_steps); i++) {
            const Json *op = json_path(json_at(want_steps, i), "do");
            int64_t began = mono_ms();
            Json result;
            const Json *both = json_get(op, "concurrent");
            if (both) {
                Both b = {.arena = arena_new(), .printer = printer, .op = json_at(both, 1)};
                Thread *t = thread_start("second", second, &b);
                Json one = apply_op(a, printer, json_at(both, 0));
                thread_join(t);
                result = json_arr();
                json_push(a, &result, one);
                json_push(a, &result, json_copy(a, &b.result));
                arena_free(b.arena);
            } else {
                result = apply_op(a, printer, op);
                shorten_message(a, &result);
            }
            int64_t took = mono_ms() - began;
            if (str_eq(json_str(json_get(op, "op")), S("sleep"))) {
                // Where Python takes long to start, the plugin may not be as far as it was when the golden was made.
                int64_t until = 0, lasted = 0, at = 0;
                json_i64(json_get(json_at(want_steps, i), "t_ms"), &until);
                json_i64(json_get(json_at(want_steps, i), "took_ms"), &lasted);
                until += lasted;
                size_t far = 0, told = 0;
                const Json *wire = json_get(&want, "wire");
                for (size_t k = 0; k < json_len(wire); k++)
                    if (json_i64(json_get(json_at(wire, k), "t_ms"), &at) && at < until) far++;
                const Json *list = json_get(&want, "status_events");
                for (size_t k = 0; k < json_len(list); k++)
                    if (json_i64(json_get(json_at(list, k), "t_ms"), &at) && at < until) told++;
                for (int64_t end = mono_ms() + 15000;
                     (log_lines(a, dir) < far || json_len(&events) < told) && mono_ms() < end;) {
                    sleep_ms(20);
                    Json more = drain(a, sub);
                    for (size_t k = 0; k < json_len(&more); k++) json_push(a, &events, *json_at(&more, k));
                }
                sleep_ms(20);
            }
            Json step = json_obj();
            json_set(a, &step, "result", result);
            json_set(a, &step, "took", json_from_i64(took));
            json_push(a, &steps, step);
        }
    }

    sleep_ms(100);
    Pids pids;
    LineList lines;
    read_log(a, dir, &pids, &lines);
    Json before = json_arr();
    for (size_t i = 0; i < pids.len; i++) json_push(a, &before, json_from_bool(alive(pids.items[i])));
    Json rest = sub ? drain(a, sub) : json_arr();
    for (size_t i = 0; i < json_len(&rest); i++) json_push(a, &events, *json_at(&rest, i));
    sub_free(sub);
    printer_unref(printer);
    devices_free(devices);
    // Nothing is left to die in the background: every child has been waited for.
    for (size_t i = 0; i < pids.len; i++) {
#ifdef _WIN32 // where python3 may be a program that starts the real one, which ends a moment after it
        for (int k = 0; k < 200 && alive(pids.items[i]); k++) sleep_ms(10);
#endif
        CHECK(!alive(pids.items[i]));
    }
    CHECK(no_children());
    sleep_ms(50);
    read_log(a, dir, &pids, &lines);

    // ---- compare ----
    for (size_t i = 0; i < pids.len; i++) {
        Str from = str_fmt(a, "pid=%lld", pids.items[i].pid), to = str_fmt(a, "pid={PID_%zu}", i + 1);
        steps = replace_all(a, &steps, from, to);
        events = replace_all(a, &events, from, to);
    }
    CHECK_INT(json_len(&steps), json_len(want_steps) - (connected && json_len(want_steps) > 1 ? 0 : 0));
    int64_t slow = 0; // how much later than the golden's a start of Python may be here
    // The recorder added an "info" step after connecting; it is replayed like any other.
    for (size_t i = 0; i < json_len(&steps) && i < json_len(want_steps); i++) {
        const Json *got = json_at(&steps, i), *w = json_at(want_steps, i);
        Json g = settled(a, json_get(got, "result"));
        Json expected = settled(a, json_get(w, "result"));
        snprintf(context, sizeof context, "%s step %zu", file, i);
        CHECK_JSON(&g, &expected);
        int64_t took = 0, limit = 0;
        json_i64(json_get(got, "took"), &took);
        json_i64(json_get(w, "took_ms"), &limit);
        if (i == 0) slow = MAX(0, took - limit) * 3;
        if (limit >= 200 && (took < limit - 30 || took > limit + 1500 + slow))
            CHECK_FAILED("took %lld ms, the golden %lld", (long long)took, (long long)limit);
    }
    snprintf(context, sizeof context, "%s events", file);
    Json want_events = json_arr();
    const Json *list = json_get(&want, "status_events");
    for (size_t i = 0; i < json_len(list); i++) json_push(a, &want_events, *json_path(json_at(list, i), "status"));
    bool loops = strcmp(file, "crash_loop.json") == 0; // the last restart falls close to the end of the sleep
    if (loops) {
        CHECK(json_len(&events) + 2 >= json_len(&want_events) && json_len(&events) <= json_len(&want_events) + 2);
        while (json_len(&events) > json_len(&want_events)) events.arr.len--;
        while (json_len(&want_events) > json_len(&events)) want_events.arr.len--;
    }
    CHECK_JSON(&events, &want_events);

    snprintf(context, sizeof context, "%s wire", file);
    Json wire = json_arr();
    for (size_t i = 0; i < lines.len; i++) {
        Json e = lines.items[i].entry;
        json_set(a, &e, "process", json_from_i64(lines.items[i].process));
        json_push(a, &wire, e);
    }
    Str prefix = path_join(a, uploads, S("physical-upload-"));
    for (size_t i = 0; i < wire.arr.len; i++) {
        Str line = json_str(json_get(&wire.arr.items[i], "line"));
        ptrdiff_t at = str_is_some(line) ? str_find(line, prefix) : -1;
        if (at >= 0)
            json_set(
                a, &wire.arr.items[i], "line",
                json_from_str(str_fmt(a, "%.*s{TEMP_PATH}%.*s", (int)at, line.ptr,
                                      (int)(line.len - (size_t)at - prefix.len - 6), line.ptr + at + prefix.len + 6)));
    }
    int64_t started = 0;
    json_i64(json_path(&want, "processes.started"), &started);
    if (loops)
        CHECK(llabs((long long)pids.len - started) <= 1);
    else
        CHECK_INT(pids.len, started);
    for (int p = 1; p <= MIN((int)pids.len, (int)started); p++) {
        Json got = written(a, &wire, p), expected = written(a, json_get(&want, "wire"), p);
        CHECK_JSON(&got, &expected);
    }
    if (!loops) CHECK_JSON(&before, json_path(&want, "processes.alive_before_drop"));
    StrList left = {};
    list_dir(a, uploads, &left, &err);
    CHECK_INT(left.len, 0);

    // The waits between starts: at least the golden's, and not much longer (the doubling and the reset).
    const Json *want_wire = json_get(&want, "wire");
    LIST(int64_t) want_starts = {};
    for (size_t i = 0; i < json_len(want_wire); i++)
        if (str_eq(json_str(json_path(json_at(want_wire, i), "ev")), S("start"))) {
            int64_t t = 0;
            json_i64(json_get(json_at(want_wire, i), "t_ms"), &t);
            list_push(a, &want_starts, t);
        }
    LIST(double) starts = {};
    for (size_t i = 0; i < lines.len; i++)
        if (str_eq(json_str(json_get(&lines.items[i].entry, "ev")), S("start")))
            list_push(a, &starts, lines.items[i].t);
    for (size_t i = 1; i < starts.len && i < want_starts.len; i++) {
        double gap = (starts.items[i] - starts.items[i - 1]) * 1000;
        double expected = (double)(want_starts.items[i] - want_starts.items[i - 1]);
        if (gap < expected - 250 || gap > expected + 250 + (double)slow)
            CHECK_FAILED("start %zu came after %.0f ms, the golden %.0f", i + 1, gap, expected);
    }
    remove_tree(a, dir, &err);
    arena_free(a);
}

PROCESS(scenario) {
    run_scenario(str_c(a, args->items[0]));
    return 0;
}

TEST(scenarios) {
    Arena *a = arena_new();
    StrList names = {};
    Err err = {};
    REQUIRE(list_dir(a, golden(a, "device/plugin"), &names, &err));
    CHECK(names.len >= 40);
    Str only = env_get("SCENARIO");
    size_t running = 0, next = 0, once = names.len;
    Proc processes[AT_ONCE];
    size_t of[AT_ONCE];
    // The scenarios have limits of half a second, which a busy computer can pass. One that fails is run again at the
    // end, by itself, and has to pass then.
    while (next < names.len || running) {
        if (next < names.len && running < (next < once ? AT_ONCE : 1)) {
            if (str_is_some(only) && !str_has(names.items[next], only)) {
                next++;
                continue;
            }
            StrList args = {};
            list_push(a, &args, names.items[next]);
            processes[running] = process_start(a, "scenario", args, FD_INHERIT);
            of[running] = next;
            running++;
            next++;
            continue;
        }
        for (size_t i = 0; i < running; i++) {
            int code = process_end(&processes[i], i ? 0 : 20);
            if (code < 0) continue;
            test_checks++;
            if (code && of[i] < once) {
                printf("%.*s failed (%d): once more\n", STR_ARG(names.items[of[i]]), code);
                list_push(a, &names, names.items[of[i]]);
            } else if (code) {
                CHECK_FAILED("scenario %.*s failed (%d)", STR_ARG(names.items[of[i]]), code);
            }
            processes[i] = processes[running - 1];
            of[i] = of[running - 1];
            running--;
            break;
        }
    }
    arena_free(a);
}

TEST_MAIN
