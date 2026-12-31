// Every scenario of tests/golden/printing, replayed against the C print manager: each step's result, the rows it
// logged, what the printers were asked and what a caller sees must be what the Rust manager did.
#include "_world.h"

#include <stdatomic.h>

#define MAX_TASKS 16

typedef struct Run Run;

typedef struct Task {
    Run *run;
    Str name;
    Json step;
    Json result;
    Arena *a;
    Thread *thread;
    atomic_bool done;
    bool aborted, joined;
} Task;

struct Run {
    Arena *a;
    World *w;
    Json saved; // name -> value
    Task tasks[MAX_TASKS];
    size_t task_count;
    int64_t seen_seq;
    size_t seen_calls;
    uint64_t offset; // the clock
    Json config;
    Json filed; // request id -> the ts of its filing row
};

// ---- outcomes -------------------------------------------------------------------------------------------------------

static Json ok_json(Arena *a, Json value) {
    Json o = json_obj();
    json_set(a, &o, "ok", value);
    return o;
}

static Json outcome(Arena *a, bool ok, Json value, const Err *err) {
    if (ok) return ok_json(a, value);
    const char *kind = err->kind == PRINT_NOT_FOUND ? "not_found" : err->kind == PRINT_REFUSED ? "refused" : "other";
    Json e = json_obj();
    json_set(a, &e, "kind", json_lit(kind));
    json_set(a, &e, "text", json_from_str(print_error_text(a, err)));
    Json o = json_obj();
    json_set(a, &o, "error", e);
    return o;
}

static Json value_of(Arena *a, const Type *t, const void *value) { return type_to_json(a, t, value); }

#define TYPED(a, ok, t, value, err) outcome((a), (ok), (ok) ? value_of((a), &(t), &(value)) : json_null(), &(err))

static Json request_json(Arena *a, const PrintRequest *r) { return value_of(a, &T_PRINT_REQUEST, r); }

static Json text_json(Str s) { return str_is_some(s) ? json_from_str(s) : json_null(); }

static Json ids_json(Arena *a, const PrintRequestList *list) {
    Json out = json_arr();
    list_for(PrintRequest, r, list) json_push(a, &out, json_from_str(r->id));
    return out;
}

// ---- what the recorder did to its output
// -----------------------------------------------------------------------------

// The Rust recorder rewrote its output before saving it, and the same is done to ours: `created` of a request (and
// `updated` of a drafted one) is the ts of its filing row, and the text of a `data` column went through serde_json's
// parser once more, which does not round every float correctly (0.9800000190734863 comes out as ...864).
static Json recorded(Run *r, const Json *v) {
    Arena *a = r->a;
    if (v->type == J_STR && str_starts(v->s, S("{\"type\":"))) {
        Json inner;
        Err err = {};
        if (!json_parse(a, v->s, &inner, &err)) die("data: %.*s", STR_ARG(err.msg));
        Json walked = recorded(r, &inner);
        return json_from_str(json_text(a, &walked));
    }
    if (v->type == J_ARR) {
        Json out = json_arr();
        for (size_t i = 0; i < v->arr.len; i++) json_push(a, &out, recorded(r, &v->arr.items[i]));
        return out;
    }
    if (v->type != J_OBJ) return *v;
    Json out = json_obj();
    for (size_t i = 0; i < v->obj.len; i++)
        json_set_str(a, &out, v->obj.fields[i].key, recorded(r, &v->obj.fields[i].value));
    const Json *id = json_get(&out, "id");
    const Json *ts = id && id->type == J_STR ? json_get_str(&r->filed, id->s) : nullptr;
    if (ts && json_get(&out, "created")) {
        json_set(a, &out, "created", *ts);
        if (str_eq(json_str(json_get(&out, "state")), S("drafted"))) json_set(a, &out, "updated", *ts);
    }
    return out;
}

// ---- reading a step -------------------------------------------------------------------------------------------------

static Str text_of(const Json *step, const char *key) { return json_str(json_get(step, key)); }

static bool flag(const Json *step, const char *key, bool otherwise) {
    return json_bool(json_get(step, key), otherwise);
}

static float num_of(const Json *v, float otherwise) {
    if (!v || v->type == J_NULL) return otherwise;
    Str s = json_str(v);
    if (str_eq(s, S("nan"))) return __builtin_nanf("");
    if (str_eq(s, S("inf"))) return __builtin_inff();
    if (str_eq(s, S("-inf"))) return -__builtin_inff();
    double d = 0;
    json_f64(v, &d);
    return (float)d;
}

static size_t printer_index(const Json *step) {
    int64_t i = 0;
    json_i64(json_get(step, "printer"), &i);
    return (size_t)i;
}

// A printer index, or a literal device id.
static Str device_of(Run *r, const Json *step) {
    Str s = text_of(step, "printer");
    return str_is_some(s) ? s : world_device(r->w, printer_index(step));
}

static Actor actor_of(const Json *step) {
    Str by = text_of(step, "by");
    return str_eq(by, S("agent")) ? ACTOR_AGENT : str_eq(by, S("system")) ? ACTOR_SYSTEM : ACTOR_PERSON;
}

static Json subst(Run *r, const Json *v) {
    Arena *a = r->a;
    if (v->type == J_STR && str_starts(v->s, S("$"))) {
        const Json *saved = json_get_str(&r->saved, str_from_pos(v->s, 1));
        if (!saved) die("nothing saved as %.*s", STR_ARG(v->s));
        return *saved;
    }
    if (v->type == J_ARR) {
        Json out = json_arr();
        for (size_t i = 0; i < v->arr.len; i++) json_push(a, &out, subst(r, &v->arr.items[i]));
        return out;
    }
    if (v->type == J_OBJ) {
        Json out = json_obj();
        for (size_t i = 0; i < v->obj.len; i++)
            json_set_str(a, &out, v->obj.fields[i].key, subst(r, &v->obj.fields[i].value));
        return out;
    }
    return *v;
}

static void save(Run *r, Str name, Json value) { json_set_str(r->a, &r->saved, str_dup(r->a, name), value); }

// ---- calls that can run in the background ---------------------------------------------------------------------------

static Json call(Run *r, Arena *a, const Json *step) {
    PrintManager *m = r->w->m;
    Str op = text_of(step, "op");
    StartPrint said = {flag(step, "bed_clear", true), flag(step, "filament_loaded", true),
                       flag(step, "level_bed", false)};
    PrintRequest out = {};
    Err err = {};
    if (str_eq(op, S("start_next"))) {
        bool ok = print_start_next(m, a, device_of(r, step), said, &out, &err);
        return TYPED(a, ok, T_PRINT_REQUEST, out, err);
    }
    if (str_eq(op, S("start_request"))) {
        bool ok = print_start_request(m, a, text_of(step, "id"), said, &out, &err);
        return TYPED(a, ok, T_PRINT_REQUEST, out, err);
    }
    if (str_eq(op, S("stage_queue"))) {
        print_stage_queue(m);
        return ok_json(a, json_null());
    }
    die("cannot be spawned: %.*s", STR_ARG(op));
}

typedef struct Call {
    Task *task;
    PrintManager *m;
} Call;

static void task_thread(void *arg) {
    Task *task = arg;
    task->result = call(task->run, task->a, &task->step);
    atomic_store(&task->done, true);
}

// Waits until everything that is going on has either ended or is being held by the test, and nothing moves any more.
static void settle(Run *r) {
    World *w = r->w;
    int64_t deadline = mono_ms() + 20000;
    int64_t head = -1;
    size_t calls = 0;
    int held = -1;
    int64_t stable_since = mono_ms();
    while (mono_ms() < deadline) {
        int running = 0;
        for (size_t i = 0; i < r->task_count; i++)
            if (!r->tasks[i].joined && !r->tasks[i].aborted && !atomic_load(&r->tasks[i].done)) running++;
        int64_t now_head = world_head(w);
        size_t now_calls = world_call_count(w);
        int now_held = world_held(w);
        if (now_head != head || now_calls != calls || now_held != held) {
            head = now_head;
            calls = now_calls;
            held = now_held;
            stable_since = mono_ms();
        } else if (mono_ms() - stable_since >= 60 && (running == 0 || held > 0)) {
            return;
        }
        sleep_ms(2);
    }
    CHECK_FAILED("did not settle");
}

static Task *task_named(Run *r, Str name) {
    for (size_t i = 0; i < r->task_count; i++)
        if (!r->tasks[i].joined && str_eq(r->tasks[i].name, name)) return &r->tasks[i];
    die("no task %.*s", STR_ARG(name));
}

static void join(Task *task) {
    thread_join(task->thread);
    task->thread = nullptr;
}

// ---- the steps ------------------------------------------------------------------------------------------------------

static DeviceStatus set_status(Run *r, const Json *step) {
    size_t i = printer_index(step);
    DeviceStatus s = {.device_id = world_device(r->w, i), .ts = now_ms()};
    Err err = {};
    if (!type_read(r->a, &T_PRINTER_STATE, json_get(step, "state"), &s.state, &err))
        die("state: %.*s", STR_ARG(err.msg));
    const Json *v;
    if ((v = json_get(step, "progress")) && v->type != J_NULL) s.progress = SOME(OptF32, num_of(v, 0));
    if ((v = json_get(step, "layer")) && v->type != J_NULL) s.layer = SOME(OptU32, (uint32_t)num_of(v, 0));
    if ((v = json_get(step, "total_layers")) && v->type != J_NULL)
        s.total_layers = SOME(OptU32, (uint32_t)num_of(v, 0));
    s.job_file = text_of(step, "job_file");
    s.job_cancelled = flag(step, "job_cancelled", false);
    s.message = text_of(step, "message");
    world_set_status(r->w, i, &s);
    return s;
}

static Json file_step(Run *r, const Json *step) {
    Arena *a = r->a;
    size_t printer = printer_index(step);
    Err err = {};
    NewPrintRequest n = {
        .device_id = str_is_some(text_of(step, "printer")) ? text_of(step, "printer") : world_device(r->w, printer),
        .title = text_of(step, "title"),
        .file_name = text_of(step, "file_name"),
        .note = text_of(step, "note"),
        .material = text_of(step, "material"),
        .preset_family = text_of(step, "preset_family"),
        .spool_id = text_of(step, "spool"),
        .time_lapse = flag(step, "time_lapse", false),
    };
    if (!type_read(a, &T_BLOB_REF, json_get(step, "gcode"), &n.gcode, &err)) die("gcode: %.*s", STR_ARG(err.msg));
    const Json *settings = json_get(step, "settings");
    if (settings && !type_read(a, &T_STRMAP, settings, &n.settings, &err)) die("settings: %.*s", STR_ARG(err.msg));
    const Json *model = json_get(step, "model");
    if (model && model->type != J_NULL) {
        BlobRef *ref = NEW(a, BlobRef);
        if (!type_read(a, &T_BLOB_REF, model, ref, &err)) die("model: %.*s", STR_ARG(err.msg));
        n.model = ref;
    }
    PrintRequest out = {};
    bool ok = print_file_request(r->w->m, a, &n, &out, &err);
    Str name = text_of(step, "save");
    if (ok && str_is_some(name)) {
        save(r, name, json_from_str(out.id));
        save(r, str_fmt(a, "%.*s_gcode", STR_ARG(name)), value_of(a, &T_BLOB_REF, &out.gcode));
    }
    return TYPED(a, ok, T_PRINT_REQUEST, out, err);
}

static Json spool_step(Run *r, const Json *step, Str op, bool *mine) {
    Arena *a = r->a;
    PrintManager *m = r->w->m;
    Str spool = text_of(step, "spool");
    Spool out = {};
    Err err = {};
    *mine = true;
    if (str_eq(op, S("add_spool"))) {
        AddSpool n = {
            .material = str_is_some(text_of(step, "material")) ? text_of(step, "material") : S("PLA"),
            .color = str_is_some(text_of(step, "color")) ? text_of(step, "color") : S("grey"),
            .brand = text_of(step, "brand"),
            .initial_g = num_of(json_get(step, "initial_g"), 1000.0F),
        };
        const Json *d = json_get(step, "diameter_mm");
        if (d && d->type != J_NULL) n.diameter_mm = SOME(OptF32, num_of(d, 0));
        bool ok = print_add_spool(m, a, &n, &out, &err);
        if (ok && str_is_some(text_of(step, "save"))) save(r, text_of(step, "save"), json_from_str(out.id));
        return TYPED(a, ok, T_SPOOL, out, err);
    }
    if (str_eq(op, S("load_spool"))) {
        const Json *p = json_get(step, "printer");
        Str device = p && p->type != J_NULL ? device_of(r, step) : STR_NONE;
        bool ok = print_load_spool(m, a, spool, device, &err);
        return outcome(a, ok, json_null(), &err);
    }
    if (str_eq(op, S("set_spool_weight"))) {
        bool ok = print_set_spool_weight(m, a, spool, num_of(json_get(step, "g"), 0), text_of(step, "note"),
                                         actor_of(step), &out, &err);
        return TYPED(a, ok, T_SPOOL, out, err);
    }
    if (str_eq(op, S("remove_spool"))) {
        bool ok = print_remove_spool(m, a, spool, &err);
        return outcome(a, ok, json_null(), &err);
    }
    if (str_eq(op, S("spool_history"))) {
        SpoolHistory history = {};
        bool ok = print_spool_history(m, a, spool, &history, &err);
        return TYPED(a, ok, T_SPOOL_HISTORY, history, err);
    }
    *mine = false;
    return json_null();
}

// The test doubles' own controls.
static Json control_step(Run *r, const Json *step, Str op, bool *mine) {
    Arena *a = r->a;
    World *w = r->w;
    Json done = ok_json(a, json_null());
    Err err = {};
    *mine = true;
    if (str_eq(op, S("put_blob"))) {
        Str data = text_of(step, "text");
        if (str_is_some(text_of(step, "hex")) && !hex_decode(a, text_of(step, "hex"), &data)) die("hex");
        BlobRef blob = {};
        if (!blob_put(a, w->blobs, data, text_of(step, "name"), text_of(step, "media_type"), &blob, &err))
            die("put: %.*s", STR_ARG(err.msg));
        Json value = value_of(a, &T_BLOB_REF, &blob);
        save(r, text_of(step, "save"), value);
        return ok_json(a, value);
    }
    if (str_eq(op, S("tamper_blob"))) {
        Str text = text_of(step, "text");
        world_tamper(w, json_str(json_get(json_get(step, "blob"), "sha256")), str_is_some(text), text);
        return done;
    }
    if (str_eq(op, S("analyzer"))) {
        Json report = world_default_report(a);
        const Json *changes = json_get(step, "report");
        for (size_t i = 0; i < changes->obj.len; i++)
            json_set_str(a, &report, changes->obj.fields[i].key, changes->obj.fields[i].value);
        lock(&w->lock);
        w->report = report;
        unlock(&w->lock);
        return done;
    }
    if (str_eq(op, S("fake"))) {
        static const char *const calls[] = {"upload", "start", "stop", "status"};
        for (size_t i = 0; i < COUNT_OF(calls); i++)
            if (json_get(step, calls[i])) world_how(w, printer_index(step), calls[i], text_of(step, calls[i]));
        return done;
    }
    if (str_eq(op, S("unregister_printer"))) {
        devices_remove(w->devices, world_device(w, printer_index(step)));
        return done;
    }
    if (str_eq(op, S("fail_log"))) {
        events_fail_for_test(w->events, flag(step, "on", true) ? "disk full" : nullptr);
        return done;
    }
    if (str_eq(op, S("set_clock"))) {
        int64_t ms = 0;
        json_i64(json_get(step, "ms"), &ms);
        r->offset = (uint64_t)ms;
        clock_set_for_test(true, BASE_MS + ms);
        return done;
    }
    if (str_eq(op, S("append_log"))) {
        const Json *events = json_get(step, "events");
        Event *decoded = NEW_N(a, Event, json_len(events));
        for (size_t i = 0; i < json_len(events); i++) {
            const Json *e = json_at(events, i);
            event_decode(a, text_of(e, "type"), 1, *e, &decoded[i]);
            // The scripts seeded requests with `created` 0; the recorder overwrote it (see recorded()).
            if (decoded[i].type == EVENT_PRINT_REQUEST_FILED) {
                PrintRequest *seeded = &decoded[i].print_request_filed.request;
                seeded->created = 0;
                if (seeded->state == PRINT_DRAFTED) seeded->updated = 0;
            }
            if (decoded[i].type == EVENT_DEVICE_STATE_CHANGED) decoded[i].device_state_changed.status.ts = now_ms();
        }
        StreamId stream = {};
        if (!type_read(a, &T_STREAM_ID, json_get(step, "stream"), &stream, &err)) die("stream: %.*s", STR_ARG(err.msg));
        if (!events_append(a, w->events, stream, decoded, json_len(events), nullptr, &err))
            die("append: %.*s", STR_ARG(err.msg));
        return done;
    }
    if (str_eq(op, S("restart"))) {
        const Json *o = json_get(step, "config");
        if (o) {
            const Json *v = json_get(o, "queue_automation");
            if (v) w->config.queue_automation = json_bool(v, true);
            if (json_len(o) != (v ? 1U : 0U)) die("a config change this test does not know");
        }
        bool ok = world_restart(w, &err);
        return outcome(a, ok, json_null(), &err);
    }
    if (str_eq(op, S("watch"))) {
        int64_t ms = 0;
        json_i64(json_get(step, "ms"), &ms);
        print_watch(w->m);
        sleep_ms(ms);
        settle(r);
        print_unwatch(w->m);
        return done;
    }
    if (str_eq(op, S("spawn"))) {
        if (r->task_count == MAX_TASKS) die("too many tasks");
        Task *task = &r->tasks[r->task_count++];
        *task =
            (Task){.run = r, .name = text_of(step, "as"), .step = subst(r, json_get(step, "call")), .a = arena_new()};
        task->thread = thread_start("task", task_thread, task);
        settle(r);
        return done;
    }
    if (str_eq(op, S("abort")) || str_eq(op, S("forget"))) {
        // The caller is gone; its thread is collected at the end.
        task_named(r, text_of(step, "task"))->aborted = true;
        return done;
    }
    if (str_eq(op, S("join"))) {
        Task *task = task_named(r, text_of(step, "task"));
        join(task);
        task->joined = true;
        return task->result;
    }
    if (str_eq(op, S("wait_upload"))) {
        CHECK(world_wait_uploads(w, printer_index(step), (int)num_of(json_get(step, "count"), 0)));
        return done;
    }
    if (str_eq(op, S("release_upload"))) {
        world_release_upload(w, printer_index(step));
        sleep_ms(10);
        settle(r);
        return done;
    }
    if (str_eq(op, S("hold_blob_read"))) {
        world_hold_read(w);
        return done;
    }
    if (str_eq(op, S("wait_blob_read"))) {
        CHECK(world_wait_reads(w, (int)num_of(json_get(step, "count"), 0)));
        return done;
    }
    if (str_eq(op, S("release_blob_read"))) {
        world_release_read(w);
        sleep_ms(10);
        settle(r);
        return done;
    }
    if (str_eq(op, S("wait_state"))) {
        PrintState want;
        if (!type_read(a, &T_PRINT_STATE, json_get(step, "state"), &want, &err)) die("state");
        for (int i = 0; i < 5000; i++) {
            if (world_state(w, text_of(step, "id")) == want) return done;
            sleep_ms(2);
        }
        CHECK_FAILED("never reached the state");
        return done;
    }
    *mine = false;
    return json_null();
}

static Json run_step(Run *r, const Json *raw) {
    // `spawn` substitutes its call itself; everything else is substituted here.
    Json step = subst(r, raw);
    Arena *a = r->a;
    PrintManager *m = r->w->m;
    Str op = text_of(&step, "op");
    Json done = ok_json(a, json_null());
    Err err = {};
    PrintRequest request = {};
    ScheduledStart scheduled = {};
    bool mine = false;
    Json result = spool_step(r, &step, op, &mine);
    if (mine) return result;
    result = control_step(r, &step, op, &mine);
    if (mine) return result;

    Str id = text_of(&step, "id");
    int64_t at_ms = 0;
    Ts now = now_ms();
    if (json_i64(json_get(&step, "now_ms"), &at_ms)) now = BASE_MS + at_ms;
    if (str_eq(op, S("file"))) return file_step(r, &step);
    if (str_eq(op, S("start_next")) || str_eq(op, S("start_request")) || str_eq(op, S("stage_queue")))
        return call(r, a, &step);
    if (str_eq(op, S("schedule_start"))) {
        json_i64(json_get(&step, "at_ms"), &at_ms);
        StartPrint said = {flag(&step, "bed_clear", true), flag(&step, "filament_loaded", true),
                           flag(&step, "level_bed", false)};
        bool ok = print_schedule(m, a, id, BASE_MS + at_ms, said, &scheduled, &err);
        return TYPED(a, ok, T_SCHEDULED_START, scheduled, err);
    }
    if (str_eq(op, S("unschedule"))) {
        bool had = false;
        bool ok = print_unschedule(m, a, device_of(r, &step), text_of(&step, "reason"), &had, &scheduled, &err);
        Json value = ok && had ? value_of(a, &T_SCHEDULED_START, &scheduled) : json_null();
        return outcome(a, ok, value, &err);
    }
    if (str_eq(op, S("start_due"))) {
        print_start_due(m, now);
        return done;
    }
    if (str_eq(op, S("cancel"))) {
        bool ok = print_cancel(m, a, id, actor_of(&step), &request, &err);
        return TYPED(a, ok, T_PRINT_REQUEST, request, err);
    }
    if (str_eq(op, S("remove_from_queue")) || str_eq(op, S("withdraw"))) {
        Actor by = str_eq(op, S("withdraw")) ? ACTOR_AGENT : actor_of(&step);
        bool ok = print_remove_from_queue(m, a, id, by, &request, &err);
        return TYPED(a, ok, T_PRINT_REQUEST, request, err);
    }
    if (str_eq(op, S("reorder"))) {
        StrList order = {};
        const Json *ids = json_get(&step, "order");
        for (size_t i = 0; i < json_len(ids); i++) list_push(a, &order, json_str(json_at(ids, i)));
        bool ok = print_reorder(m, a, &order, &err);
        return outcome(a, ok, json_null(), &err);
    }
    if (str_eq(op, S("get"))) {
        bool ok = print_get(m, a, id, &request, &err);
        return TYPED(a, ok, T_PRINT_REQUEST, request, err);
    }
    if (str_eq(op, S("queue"))) {
        QueueView q;
        print_queue(m, a, &q);
        return ok_json(a, value_of(a, &T_QUEUE_VIEW, &q));
    }
    if (str_eq(op, S("list_requests"))) {
        PrintRequestList list;
        print_list(m, a, &list);
        Json out = json_arr();
        list_for(PrintRequest, it, &list) json_push(a, &out, request_json(a, it));
        return ok_json(a, out);
    }
    if (str_eq(op, S("request_of_file"))) {
        bool found = print_request_of_file(m, a, device_of(r, &step), text_of(&step, "file"), &request);
        return ok_json(a, found ? request_json(a, &request) : json_null());
    }
    if (str_eq(op, S("availability"))) {
        DeviceAvailability out;
        bool ok = print_availability_at(m, a, device_of(r, &step), now, &out, &err);
        return TYPED(a, ok, T_DEVICE_AVAILABILITY, out, err);
    }
    if (str_eq(op, S("set_printer"))) {
        set_status(r, &step);
        return done;
    }
    if (str_eq(op, S("report"))) {
        DeviceStatus status = set_status(r, &step);
        bool ok = pm_observe(m, a, &status, now, &err);
        return outcome(a, ok, json_null(), &err);
    }
    if (str_eq(op, S("refresh_device"))) {
        bool ok = pm_refresh_device(m, a, device_of(r, &step), &err);
        return outcome(a, ok, json_null(), &err);
    }
    if (str_eq(op, S("check_offline"))) {
        print_check_offline(m, now);
        return done;
    }
    die("unknown op %.*s", STR_ARG(op));
}

// ---- what a caller can see ------------------------------------------------------------------------------------------

static Json view(Run *r) {
    Arena *a = r->a;
    World *w = r->w;
    PrintManager *m = w->m;
    Json out = json_obj();
    QueueView q;
    print_queue(m, a, &q);
    json_set(a, &out, "queue", ids_json(a, &q.queue));
    json_set(a, &out, "active", ids_json(a, &q.active));
    Json scheduled = json_arr();
    list_for(ScheduledStart, s, &q.scheduled) json_push(a, &scheduled, value_of(a, &T_SCHEDULED_START, s));
    json_set(a, &out, "scheduled", scheduled);
    json_set(a, &out, "on_printer", value_of(a, &T_STR_LIST, &q.on_printer));

    PrintRequestList all;
    print_list(m, a, &all);
    Json requests = json_arr();
    list_for(PrintRequest, it, &all) {
        Json o = json_obj();
        json_set(a, &o, "id", json_from_str(it->id));
        json_set(a, &o, "state", value_of(a, &T_PRINT_STATE, &it->state));
        json_set(a, &o, "reason", text_json(it->reason));
        json_set(a, &o, "file", json_from_str(printer_file(a, it)));
        json_push(a, &requests, o);
    }
    json_set(a, &out, "requests", requests);

    SpoolList spools;
    print_spools(m, a, &spools);
    Json spool_list = json_arr();
    list_for(Spool, s, &spools) json_push(a, &spool_list, value_of(a, &T_SPOOL, s));
    json_set(a, &out, "spools", spool_list);
    json_set(a, &out, "waiting_count", json_from_u64(print_waiting(m)));

    Json availability = json_arr(), uses = json_arr();
    for (size_t i = 0; i < w->printer_count; i++) {
        json_push(a, &uses, json_from_u64(print_bed_uses(m, world_device(w, i))));
        DeviceAvailability v;
        Err err = {};
        Json o = json_obj();
        if (print_availability_at(m, a, world_device(w, i), now_ms(), &v, &err)) {
            json_set(a, &o, "state", value_of(a, &T_PRINTER_STATE, &v.state));
            json_set(a, &o, "available", json_from_bool(v.available));
            json_set(a, &o, "current", v.current ? json_from_str(v.current->id) : json_null());
            json_set(a, &o, "next", v.next ? json_from_str(v.next->id) : json_null());
            json_set(a, &o, "queued", json_from_u64(v.queued));
            json_set(a, &o, "loaded_spool", v.loaded_spool ? json_from_str(v.loaded_spool->id) : json_null());
            json_set(a, &o, "attention", text_json(v.attention));
        } else {
            json_set(a, &o, "error", json_from_str(print_error_text(a, &err)));
        }
        json_push(a, &availability, o);
    }
    json_set(a, &out, "availability", availability);
    json_set(a, &out, "bed_uses", uses);
    return out;
}

static Json new_rows(Run *r) {
    Arena *a = r->a;
    StoredEventList rows = {};
    Err err = {};
    if (!events_read_all(a, r->w->events, r->seen_seq, UINT32_MAX, &rows, &err)) die("read: %.*s", STR_ARG(err.msg));
    Json out = json_arr();
    list_for(StoredEvent, row, &rows) {
        Json o = json_obj();
        json_set(a, &o, "seq", json_from_i64(row->seq));
        json_set(a, &o, "ts", json_from_i64(row->ts));
        json_set(a, &o, "stream", json_from_str(stream_key(a, row->stream)));
        json_set(a, &o, "type", json_from_str(event_type_name(&row->event)));
        json_set(a, &o, "v", json_from_u64(row->event.type == EVENT_UNKNOWN ? row->event.unknown.v : 1));
        json_set(a, &o, "data", json_from_str(event_stored_text(a, &row->event)));
        if (row->event.type == EVENT_PRINT_REQUEST_FILED)
            json_set_str(a, &r->filed, str_dup(a, row->event.print_request_filed.request.id), json_from_i64(row->ts));
        json_push(a, &out, o);
        r->seen_seq = row->seq;
    }
    return out;
}

static Json new_calls(Run *r) {
    Json out = json_arr();
    lock(&r->w->lock);
    for (; r->seen_calls < r->w->calls.arr.len; r->seen_calls++)
        json_push(r->a, &out, json_copy(r->a, &r->w->calls.arr.items[r->seen_calls]));
    unlock(&r->w->lock);
    return out;
}

static bool matches(Run *r, const char *what, size_t step, const Json *raw, const Json *want) {
    test_checks++;
    Arena *a = r->a;
    Json normalised = recorded(r, raw);
    const Json *got = &normalised;
    if (json_eq(got, want)) return true;
    Str g = json_text(a, got), w = json_text(a, want);
    // Show from a little before the first difference.
    size_t at = 0;
    while (at < g.len && at < w.len && g.ptr[at] == w.ptr[at]) at++;
    size_t from = at > 120 ? at - 120 : 0;
    CHECK_FAILED("step %zu, %s differs:\n   got  ...%.*s\n   want ...%.*s", step, what, (int)MIN(g.len - from, 500),
                 g.ptr + from, (int)MIN(w.len - from, 500), w.ptr + from);
    return false;
}

static bool run_scenario(const char *name, const Json *scenario, Arena *a) {
    PrintConfig config = world_config();
    const Json *c = json_get(scenario, "config");
    int64_t ms = 0;
#define MS(field, key)                                                                                                 \
    do {                                                                                                               \
        if (!json_i64(json_get(c, key), &ms)) die("config %s", key);                                                   \
        config.field = ms;                                                                                             \
    } while (0)
    MS(offline_grace, "offline_grace_ms");
    MS(start_grace, "start_grace_ms");
    MS(poll_interval, "poll_interval_ms");
    MS(rescan_interval, "rescan_interval_ms");
    MS(queue_interval, "queue_interval_ms");
    MS(schedule_window, "schedule_window_ms");
    MS(stage_retry, "stage_retry_ms");
    MS(send_timeout, "send_timeout_ms");
#undef MS
    config.done_progress = num_of(json_get(c, "done_progress"), 0);
    config.queue_automation = json_bool(json_get(c, "queue_automation"), true);

    Run *r = xmalloc(sizeof *r);
    r->a = a;
    r->w = world_new(a, json_get(scenario, "printers"), &config);
    r->saved = json_obj();
    r->filed = json_obj();
    for (size_t i = 0; i < r->w->printer_count; i++)
        save(r, str_fmt(a, "printer%zu", i), json_from_str(world_device(r->w, i)));

    bool good = true;
    int failures = test_failures;
    Json last_view = json_null();
    Json empty = json_arr();
    const Json *steps = json_get(scenario, "steps");
    for (size_t i = 0; good && i < json_len(steps); i++) {
        const Json *entry = json_at(steps, i);
        Json result = run_step(r, json_get(entry, "step"));
        Json rows = new_rows(r);
        good &= matches(r, "result", i, &result, json_get(entry, "result"));
        const Json *events = json_get(entry, "events");
        good &= matches(r, "events", i, &rows, events ? events : &empty);
        const Json *calls = json_get(entry, "device_calls");
        Json made = new_calls(r);
        good &= matches(r, "device calls", i, &made, calls ? calls : &empty);
        const Json *seen = json_get(entry, "view");
        if (seen) last_view = *seen;
        Json now = view(r);
        good &= matches(r, "view", i, &now, &last_view);
        if (!good) {
            Str text = json_text(a, json_get(entry, "step"));
            fprintf(stderr, "   in %s, step %zu: %.*s\n", name, i, (int)MIN(text.len, 300), text.ptr);
        }
    }
    if (good) {
        int64_t analyzed = 0;
        json_i64(json_get(scenario, "analyzer_calls"), &analyzed);
        CHECK_INT(r->w->analyzer_calls, analyzed);
        QueueView q;
        print_queue(r->w->m, a, &q);
        Json final = value_of(a, &T_QUEUE_VIEW, &q);
        matches(r, "final queue", 0, &final, json_get(scenario, "final_queue"));
        // The server is started again over the same log: what it sees and what it writes on opening.
        events_fail_for_test(r->w->events, nullptr);
        Err err = {};
        if (!world_restart(r->w, &err)) die("restart: %.*s", STR_ARG(err.msg));
        Json after = view(r);
        Json rows = new_rows(r);
        matches(r, "view after restart", 0, &after, json_path(scenario, "after_restart.view"));
        matches(r, "rows written on restart", 0, &rows, json_path(scenario, "after_restart.events"));
    }

    // Let go of everything that is held, then collect the callers.
    lock(&r->w->lock);
    r->w->drain = true;
    cond_wake(&r->w->changed);
    unlock(&r->w->lock);
    for (size_t i = 0; i < r->task_count; i++) {
        if (r->tasks[i].thread) join(&r->tasks[i]);
        arena_free(r->tasks[i].a);
    }
    world_free(r->w);
    free(r);
    return test_failures == failures;
}

static const char *only; // $SCENARIO: a part of a name

TEST(scenarios) {
    Arena *a = arena_new();
    Json index;
    Err err = {};
    REQUIRE(json_parse(a, golden_read(a, "printing/index.json"), &index, &err));
    const Json *names = json_get(&index, "scenarios");
    int passed = 0, ran = 0;
    for (size_t i = 0; i < json_len(names); i++) {
        Str name = json_str(json_at(names, i));
        const char *c = str_c(a, name);
        if (only && !strstr(c, only)) continue;
        Arena *one = arena_new();
        Str path = str_fmt(one, "printing/scenarios/%s.json", c);
        Json scenario;
        if (!json_parse(one, golden_read(one, str_c(one, path)), &scenario, &err)) die("scenario %s", c);
        test_context = c;
        ran++;
        int before = test_failures;
        bool matched = run_scenario(c, &scenario, one);
        int64_t limit = 0;
        json_i64(json_path(&scenario, "config.send_timeout_ms"), &limit);
        if (!matched && limit < 1000) { // a busy computer can take longer than that to send a file
            printf("%s: once more\n", c);
            test_failures = before;
            matched = run_scenario(c, &scenario, one);
        }
        if (matched)
            passed++;
        else
            fprintf(stderr, "scenario %s does not match\n", c);
        arena_free(one);
    }
    printf("%d of %d scenarios match\n", passed, ran);
    if (!only) CHECK_INT(ran, 124);
    CHECK_INT(passed, ran);
    arena_free(a);
}

TEST(pure) {
    Arena *a = arena_new();
    Run run = {.a = a, .filed = json_obj()};
    Json pure;
    Err err = {};
    REQUIRE(json_parse(a, golden_read(a, "printing/pure.json"), &pure, &err));
    const Json *times = json_get(&pure, "validate_schedule_time");
    for (size_t i = 0; i < json_len(times); i++) {
        const Json *t = json_at(times, i);
        int64_t at = 0, now = 0;
        json_i64(json_get(t, "at"), &at);
        json_i64(json_get(t, "now"), &now);
        Err refused = {};
        bool ok = print_check_schedule_time(a, at, now, &refused);
        Json got = outcome(a, ok, json_null(), &refused);
        matches(&run, "validate_schedule_time", i, &got, json_get(t, "result"));
    }
    const Json *files = json_get(&pure, "printer_file");
    for (size_t i = 0; i < json_len(files); i++) {
        const Json *f = json_at(files, i);
        PrintRequest r = {.id = text_of(f, "id"), .title = text_of(f, "title"), .file_name = text_of(f, "file_name")};
        CHECK_STR(printer_file(a, &r), text_of(f, "printer_file"));
    }
    Json moves = json_arr(), terminal = json_arr();
    for (PrintState from = PRINT_DRAFTED; from <= PRINT_EXPIRED; from++) {
        if (print_state_terminal(from)) json_push(a, &terminal, value_of(a, &T_PRINT_STATE, &from));
        for (PrintState to = PRINT_DRAFTED; to <= PRINT_EXPIRED; to++) {
            if (!print_state_can_become(from, to)) continue;
            Json pair = json_arr();
            json_push(a, &pair, value_of(a, &T_PRINT_STATE, &from));
            json_push(a, &pair, value_of(a, &T_PRINT_STATE, &to));
            json_push(a, &moves, pair);
        }
    }
    matches(&run, "allowed moves", 0, &moves, json_get(&pure, "allowed_moves"));
    matches(&run, "terminal states", 0, &terminal, json_get(&pure, "terminal"));
    arena_free(a);
}

int main(int argc, char **argv) {
    only = getenv("SCENARIO");
    return test_run(argc, argv);
}
