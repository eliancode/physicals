#include "_world.h"

#include <math.h>
#include <stdatomic.h>

// ---- the fake printer -----------------------------------------------------------------------------------------------

static bool is_ok(const char *how) { return how[0] == 0 || strcmp(how, "ok") == 0; }

static bool device_failure(Arena *a, Err *err, const char *how, const char *what) {
    DeviceErr kind = strcmp(how, "refused") == 0       ? DEVICE_REFUSED
                     : strcmp(how, "unsupported") == 0 ? DEVICE_UNSUPPORTED
                     : strcmp(how, "other") == 0       ? DEVICE_OTHER
                                                       : DEVICE_UNREACHABLE;
    return fail(a, err, kind, "%s", what);
}

// Callers hold w->lock.
static Json *record(TestPrinter *p, const char *call) {
    World *w = p->w;
    Json entry = json_obj();
    json_set(w->calls_arena, &entry, "printer", json_from_i64(p->index));
    json_set(w->calls_arena, &entry, "call", json_lit(call));
    return json_push(w->calls_arena, &w->calls, entry);
}

static bool fake_status_op(Printer *base, Arena *a, DeviceStatus *out, Err *err) {
    TestPrinter *p = (TestPrinter *)base;
    lock(&p->w->lock);
    bool ok = true;
    if (is_ok(p->status))
        type_copy(a, &T_DEVICE_STATUS, out, &p->current);
    else if (strcmp(p->status, "refused") == 0)
        ok = device_failure(a, err, p->status, "not now");
    else
        ok = device_failure(a, err, p->status, "no route to host");
    unlock(&p->w->lock);
    return ok;
}

static bool fake_upload_op(Printer *base, Arena *a, Str file_name, Str data, Cancel *cancel, Err *err) {
    TestPrinter *p = (TestPrinter *)base;
    World *w = p->w;
    lock(&w->lock);
    p->entered++;
    cond_wake(&w->changed);
    if (strcmp(p->upload, "hold") == 0) {
        p->was_held = true;
        w->held++;
        while (p->permits == 0 && !w->drain && !cancel_fired(cancel)) cond_wait_ms(&w->changed, &w->lock, 5);
        w->held--;
        if (p->permits == 0 && !w->drain) {
            // Given up on: the printer never got it.
            unlock(&w->lock);
            return fail(a, err, DEVICE_UNREACHABLE, "cancelled");
        }
        if (p->permits > 0) p->permits--;
    } else if (p->was_held) {
        // Once a send was held, later ones take a moment, so the one that was held goes on first.
        unlock(&w->lock);
        sleep_ms(40);
        lock(&w->lock);
    }
    bool ok = is_ok(p->upload) || strcmp(p->upload, "hold") == 0;
    Json *entry = record(p, "upload");
    json_set(w->calls_arena, entry, "file", json_from_str(str_dup(w->calls_arena, file_name)));
    json_set(w->calls_arena, entry, "size", json_from_u64(data.len));
    json_set(w->calls_arena, entry, "sha256", json_from_str(sha256_hex(w->calls_arena, data)));
    json_set(w->calls_arena, entry, "ok", json_from_bool(ok));
    if (!ok) device_failure(a, err, p->upload, strcmp(p->upload, "refused") == 0 ? "storage full" : "connection reset");
    unlock(&w->lock);
    return ok;
}

static bool fake_start_op(Printer *base, Arena *a, Str file_name, StartOptions opts, Err *err) {
    TestPrinter *p = (TestPrinter *)base;
    World *w = p->w;
    lock(&w->lock);
    bool ok = is_ok(p->start);
    Json *entry = record(p, "start");
    json_set(w->calls_arena, entry, "file", json_from_str(str_dup(w->calls_arena, file_name)));
    json_set(w->calls_arena, entry, "level_bed", json_from_bool(opts.level_bed));
    json_set(w->calls_arena, entry, "time_lapse", json_from_bool(opts.time_lapse));
    json_set(w->calls_arena, entry, "ok", json_from_bool(ok));
    if (!ok) device_failure(a, err, p->start, strcmp(p->start, "refused") == 0 ? "door open" : "no answer");
    unlock(&w->lock);
    return ok;
}

static bool fake_stop_op(Printer *base, Arena *a, Err *err) {
    TestPrinter *p = (TestPrinter *)base;
    World *w = p->w;
    lock(&w->lock);
    bool ok = is_ok(p->stop);
    Json *entry = record(p, "stop");
    json_set(w->calls_arena, entry, "ok", json_from_bool(ok));
    if (!ok) device_failure(a, err, p->stop, "no route");
    unlock(&w->lock);
    return ok;
}

static void fake_free_op(Printer *base) {
    TestPrinter *p = (TestPrinter *)base;
    topic_free(p->base.updates);
    arena_free(p->status_arena);
    free(p);
}

static const PrinterOps fake_ops = {
    .status = fake_status_op,
    .upload = fake_upload_op,
    .start = fake_start_op,
    .stop = fake_stop_op,
    .free = fake_free_op,
};

static TestPrinter *printer_new(World *w, int index, const Json *profile) {
    TestPrinter *p = xmalloc(sizeof *p);
    p->base.ops = &fake_ops;
    atomic_init(&p->base.refs, 1);
    Str id = str_fmt(w->a, "dev_%032x", index + 1);
    p->base.info = (DeviceInfo){.id = id,
                                .kind = DEVICE_PRINTER,
                                .driver = S("fake"),
                                .name = str_fmt(w->a, "printer %d", index),
                                .model = S("Fake")};
    Err err = {};
    if (!type_read(w->a, &T_PRINTER_PROFILE, profile, &p->base.profile, &err)) die("profile: %.*s", STR_ARG(err.msg));
    p->base.updates = topic_new(64);
    p->w = w;
    p->index = index;
    p->status_arena = arena_new();
    p->current = (DeviceStatus){.device_id = id, .state = PRINTER_IDLE, .ts = now_ms()};
    return p;
}

// ---- the doubles the manager is given -------------------------------------------------------------------------------

Json world_default_report(Arena *a) {
    return json_const(a,
                      "{\"layers\":120,\"time_s\":5400,\"filament_g\":42.5,\"max_nozzle_c\":220.0,"
                      "\"max_bed_c\":60.0,\"bounds_mm\":[10.0,10.0,0.2,90.0,90.0,24.0],"
                      "\"checks\":[{\"name\":\"homes_first\",\"ok\":true,\"detail\":\"G28 before the first move\"}]}");
}

// Non-finite numbers are written as the strings "nan", "inf" and "-inf".
static float number(const Json *v) {
    Str s = json_str(v);
    if (str_eq(s, S("nan"))) return NAN;
    if (str_eq(s, S("inf"))) return INFINITY;
    if (str_eq(s, S("-inf"))) return -INFINITY;
    double d = 0;
    if (!json_f64(v, &d)) die("a number");
    return (float)d;
}

static void analyze(void *ctx, Arena *a, Str gcode, const PrinterProfile *profile, Str material, GcodeReport *out) {
    World *w = ctx;
    lock(&w->lock);
    w->analyzer_calls++;
    const Json *r = &w->report;
    *out = (GcodeReport){
        .layers = (uint32_t)number(json_get(r, "layers")),
        .time_s = (uint32_t)number(json_get(r, "time_s")),
        .filament_mm = 14000,
        .filament_g = number(json_get(r, "filament_g")),
        .max_nozzle_c = number(json_get(r, "max_nozzle_c")),
        .max_bed_c = number(json_get(r, "max_bed_c")),
        .material = S("PLA"),
        .layer_height_mm = 0.2F,
        .first_layer_z_mm = 0.2F,
        .extruded_mm = 14000,
    };
    for (size_t i = 0; i < 6; i++) out->bounds_mm[i] = number(json_at(json_get(r, "bounds_mm"), i));
    const Json *checks = json_get(r, "checks");
    for (size_t i = 0; i < json_len(checks); i++) {
        const Json *c = json_at(checks, i);
        list_push(a, &out->checks,
                  (GcodeCheck){str_dup(a, json_str(json_get(c, "name"))), json_bool(json_get(c, "ok"), false),
                               str_dup(a, json_str(json_get(c, "detail")))});
    }
    unlock(&w->lock);
}

static bool read_blob(void *ctx, Arena *a, BlobStore *blobs, Str sha256, Str *out, Err *err) {
    World *w = ctx;
    lock(&w->lock);
    if (w->hold_read) {
        w->hold_read = false;
        w->reads_held_ever++;
        w->held++;
        cond_wake(&w->changed);
        while (w->read_permits == 0 && !w->drain) cond_wait_ms(&w->changed, &w->lock, 5);
        if (w->read_permits > 0) w->read_permits--;
        w->held--;
    }
    for (size_t i = 0; i < w->tampered_count; i++) {
        Tampered *t = &w->tampered[i];
        if (!str_eq(t->sha256, sha256)) continue;
        bool present = t->present;
        if (present) *out = str_dup(a, t->data);
        unlock(&w->lock);
        return present || fail(a, err, STORE_NOT_FOUND, "not found: blob %.*s", STR_ARG(sha256));
    }
    unlock(&w->lock);
    return blob_get(a, blobs, sha256, out, err);
}

// ---- the workshop ---------------------------------------------------------------------------------------------------

static int64_t reach_clock(void *ctx) {
    World *w = ctx;
    return mono_ms() + atomic_load(&w->skipped_ms);
}

PrintConfig world_config(void) {
    PrintConfig c = print_config_default();
    c.start_grace = 0;
    c.poll_interval = 20;
    c.rescan_interval = 20;
    return c;
}

bool world_restart(World *w, Err *err) {
    PrintConfig config = w->config;
    config.analyze = analyze;
    config.analyze_ctx = w;
    config.read_blob = read_blob;
    config.read_blob_ctx = w;
    config.reach_clock = reach_clock;
    config.reach_clock_ctx = w;
    PrintManager *m = print_open(w->a, w->events, w->blobs, w->devices, &config, err);
    if (!m) return false;
    if (w->manager_count == MAX_MANAGERS) die("too many restarts");
    w->managers[w->manager_count++] = m;
    w->m = m;
    return true;
}

World *world_new(Arena *a, const Json *profiles, const PrintConfig *config) {
    ids_set_for_test(true);
    clock_set_for_test(true, BASE_MS);
    World *w = xmalloc(sizeof *w);
    w->a = a;
    w->dir = temp_dir(a, "printing");
    w->config = *config;
    mutex_init(&w->lock);
    cond_init(&w->changed);
    w->calls_arena = arena_new();
    w->calls = json_arr();
    w->report = world_default_report(a);
    w->events = events_open_memory();
    Err err = {};
    w->blobs = blobs_open(a, path_join(a, w->dir, S("blobs")), &err);
    if (!w->blobs) die("blobs: %.*s", STR_ARG(err.msg));
    w->devices = devices_new(0);
    for (size_t i = 0; i < json_len(profiles); i++) {
        TestPrinter *p = printer_new(w, (int)i, json_at(profiles, i));
        w->printers[w->printer_count++] = p;
        printer_ref(&p->base); // one for the test, one for the registry
        devices_add(w->devices, &p->base);
    }
    if (!world_restart(w, &err)) die("open: %.*s", STR_ARG(err.msg));
    return w;
}

World *world_simple(Arena *a, size_t printers) {
    Json profiles = json_arr();
    for (size_t i = 0; i < printers; i++)
        json_push(a, &profiles,
                  json_const(a, "{\"bed_mm\":[256.0,256.0,256.0],\"nozzle_mm\":0.4,\"preset_family\":\"elegoo-cc2\","
                                "\"materials\":[\"PLA\",\"PETG\"],\"time_lapse\":true}"));
    PrintConfig config = world_config();
    return world_new(a, &profiles, &config);
}

void world_free(World *w) {
    lock(&w->lock);
    w->drain = true;
    cond_wake(&w->changed);
    unlock(&w->lock);
    for (size_t i = w->manager_count; i-- > 0;) print_close(w->managers[i]);
    for (size_t i = 0; i < w->printer_count; i++) printer_unref(&w->printers[i]->base);
    devices_free(w->devices);
    events_close(w->events);
    blobs_close(w->blobs);
    Err err = {};
    remove_tree(w->a, w->dir, &err);
    arena_free(w->calls_arena);
    pthread_mutex_destroy(&w->lock);
    pthread_cond_destroy(&w->changed);
    free(w);
}

Str world_device(const World *w, size_t printer) { return w->printers[printer]->base.info.id; }

BlobRef world_blob(World *w, Str text, Str name) {
    BlobRef blob = {};
    Err err = {};
    if (!blob_put(w->a, w->blobs, text, name, STR_NONE, &blob, &err)) die("put: %.*s", STR_ARG(err.msg));
    return blob;
}

void world_set_status(World *w, size_t printer, const DeviceStatus *status) {
    TestPrinter *p = w->printers[printer];
    lock(&w->lock);
    Arena *next = arena_new();
    type_copy(next, &T_DEVICE_STATUS, &p->current, status);
    arena_free(p->status_arena);
    p->status_arena = next;
    unlock(&w->lock);
    printer_send_update(&p->base, status);
}

DeviceStatus world_status(World *w, size_t printer, PrinterState state, OptF32 progress, Str job_file) {
    DeviceStatus s = {.device_id = world_device(w, printer),
                      .state = state,
                      .ts = now_ms(),
                      .progress = progress,
                      .job_file = job_file};
    world_set_status(w, printer, &s);
    return s;
}

void world_how(World *w, size_t printer, const char *call, Str how) {
    TestPrinter *p = w->printers[printer];
    lock(&w->lock);
    char *slot = strcmp(call, "upload") == 0  ? p->upload
                 : strcmp(call, "start") == 0 ? p->start
                 : strcmp(call, "stop") == 0  ? p->stop
                                              : p->status;
    size_t n = MIN(how.len, sizeof p->upload - 1);
    memcpy(slot, how.ptr, n);
    slot[n] = 0;
    cond_wake(&w->changed);
    unlock(&w->lock);
}

void world_release_upload(World *w, size_t printer) {
    lock(&w->lock);
    w->printers[printer]->permits++;
    cond_wake(&w->changed);
    unlock(&w->lock);
}

void world_hold_read(World *w) {
    lock(&w->lock);
    w->hold_read = true;
    unlock(&w->lock);
}

void world_release_read(World *w) {
    lock(&w->lock);
    w->read_permits++;
    cond_wake(&w->changed);
    unlock(&w->lock);
}

void world_tamper(World *w, Str sha256, bool present, Str data) {
    lock(&w->lock);
    size_t at = 0;
    while (at < w->tampered_count && !str_eq(w->tampered[at].sha256, sha256)) at++;
    if (at == w->tampered_count) {
        if (at == MAX_TAMPERED) die("too many tampered blobs");
        w->tampered_count++;
    }
    w->tampered[at] = (Tampered){str_dup(w->a, sha256), str_dup(w->a, data), present};
    unlock(&w->lock);
}

static bool wait_count(World *w, const int *count, int want) {
    int64_t deadline = mono_ms() + 20000;
    lock(&w->lock);
    while (*count < want && mono_ms() < deadline) cond_wait_ms(&w->changed, &w->lock, 5);
    bool ok = *count >= want;
    unlock(&w->lock);
    return ok;
}

bool world_wait_uploads(World *w, size_t printer, int count) {
    return wait_count(w, &w->printers[printer]->entered, count);
}

bool world_wait_reads(World *w, int count) { return wait_count(w, &w->reads_held_ever, count); }

size_t world_call_count(World *w) {
    lock(&w->lock);
    size_t n = w->calls.arr.len;
    unlock(&w->lock);
    return n;
}

size_t world_count_calls(World *w, const char *call) {
    size_t n = 0;
    lock(&w->lock);
    for (size_t i = 0; i < w->calls.arr.len; i++)
        if (str_eq(json_str(json_get(&w->calls.arr.items[i], "call")), str_from(call))) n++;
    unlock(&w->lock);
    return n;
}

int world_held(World *w) {
    lock(&w->lock);
    int held = w->held;
    unlock(&w->lock);
    return held;
}

Str world_file(World *w, size_t printer, const char *title) {
    Str gcode = str_fmt(w->a, "G28\nG1 X10 Y10 E1 ; %s\n", title);
    NewPrintRequest n = {
        .device_id = world_device(w, printer),
        .title = str_from(title),
        .file_name = str_from(title),
        .note = S(""),
        .gcode = world_blob(w, gcode, S("part.gcode")),
        .material = S("PLA"),
        .preset_family = S("elegoo-cc2"),
        .spool_id = STR_NONE,
    };
    PrintRequest r = {};
    Err err = {};
    if (!print_file_request(w->m, w->a, &n, &r, &err)) die("file: %.*s", STR_ARG(err.msg));
    return r.id;
}

PrintState world_state(World *w, Str id) {
    PrintRequest r = {};
    Err err = {};
    Arena *a = arena_new();
    if (!print_get(w->m, a, id, &r, &err)) die("get: %.*s", STR_ARG(err.msg));
    arena_free(a);
    return r.state;
}

int64_t world_head(World *w) {
    int64_t seq = 0;
    Err err = {};
    Arena *a = arena_new();
    if (!events_head(a, w->events, &seq, &err)) die("head: %.*s", STR_ARG(err.msg));
    arena_free(a);
    return seq;
}
