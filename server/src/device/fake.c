// The fake printer for tests and the demo, and its driver `fake`.
//
// Time is manual unless auto_tick_ms is set: a print goes Idle -> Preparing -> Printing -> Finished as fake_advance
// ticks. `mutex` guards everything that changes (the status, the files, the records, the injected errors, the hold);
// the arena grows only while it is held.
#include "device/internal.h"

#include <math.h>
#include <stdatomic.h>

#define AMBIENT_C 25.0f
#define OPS (FAKE_SNAPSHOT + 1)

typedef struct FakeFile {
    Str name;
    char *data;
    size_t len;
} FakeFile;

typedef struct Injected {
    FakeOp op;
    DeviceErr kind;
    Str detail;
} Injected;

struct FakePrinter {
    Printer base;
    Arena *arena;
    FakeConfig config;
    Mutex mutex;
    Cond released;
    DeviceStatus status;
    LIST(FakeFile) files;
    StrList uploads, commands;
    FakeStartList starts;
    LIST(Injected) injected;
    uint32_t prepare_done, print_done;
    bool hold;
    int entered;
    Cancel *stop;
    Thread *ticker;
};

FakeConfig fake_config_default(void) {
    static Str materials[] = {{"PLA", 3}, {"PETG", 4}};
    return (FakeConfig){.model = S("Fake Printer"),
                        .bed_mm = {256, 256, 256},
                        .nozzle_mm = 0.4f,
                        .preset_family = S("fake"),
                        .materials = {materials, COUNT_OF(materials), COUNT_OF(materials)},
                        .prepare_ticks = 2,
                        .print_ticks = 10,
                        .total_layers = 100,
                        .seconds_per_tick = 60,
                        .nozzle_target_c = 220,
                        .bed_target_c = 60};
}

// ---- inside the printer (mutex held) --------------------------------------------------------------------------------

static void publish(FakePrinter *p) {
    p->status.ts = now_ms();
    printer_send_update(&p->base, &p->status);
}

static void clear_job(FakePrinter *p) {
    DeviceStatus *s = &p->status;
    s->progress = (OptF32){};
    s->layer = s->total_layers = s->remaining_s = (OptU32){};
    s->job_file = STR_NONE;
    p->prepare_done = p->print_done = 0;
}

// One tick; true when the status changed.
static bool tick(FakePrinter *p) {
    const FakeConfig *c = &p->config;
    DeviceStatus *s = &p->status;
    uint32_t prepare = MAX(c->prepare_ticks, 1), print = MAX(c->print_ticks, 1);
    if (s->state == PRINTER_PREPARING) {
        p->prepare_done++;
        float f = MIN((float)p->prepare_done / (float)prepare, 1.0f);
        s->nozzle_c = SOME(OptF32, AMBIENT_C + (c->nozzle_target_c - AMBIENT_C) * f);
        s->bed_c = SOME(OptF32, AMBIENT_C + (c->bed_target_c - AMBIENT_C) * f);
        if (p->prepare_done >= prepare) {
            s->state = PRINTER_PRINTING;
            s->progress = SOME(OptF32, 0.0f);
            s->layer = SOME(OptU32, 1);
            s->remaining_s = SOME(OptU32, print * c->seconds_per_tick);
        }
        return true;
    }
    if (s->state != PRINTER_PRINTING) return false;
    p->print_done++;
    float progress = MIN((float)p->print_done / (float)print, 1.0f);
    uint32_t total = c->total_layers;
    uint32_t layer = (uint32_t)ceilf(progress * (float)total);
    s->progress = SOME(OptF32, progress);
    s->layer = SOME(OptU32, MIN(MAX(layer, MIN(total, 1)), total));
    s->remaining_s = SOME(OptU32, (print > p->print_done ? print - p->print_done : 0) * c->seconds_per_tick);
    if (p->print_done >= print) {
        s->state = PRINTER_FINISHED;
        s->progress = SOME(OptF32, 1.0f);
        s->layer = SOME(OptU32, total);
        s->remaining_s = SOME(OptU32, 0);
        s->nozzle_c = s->bed_c = SOME(OptF32, AMBIENT_C);
    }
    return true;
}

// Before every command: an injected error first, then offline.
static bool gate(FakePrinter *p, Arena *a, FakeOp op, Err *err) {
    for (size_t i = 0; i < p->injected.len; i++)
        if (p->injected.items[i].op == op) {
            Injected it = p->injected.items[i];
            list_remove(&p->injected, i);
            return fail(a, err, (int)it.kind, "%.*s", STR_ARG(it.detail));
        }
    if (p->status.state == PRINTER_OFFLINE && op != FAKE_STATUS)
        return fail(a, err, DEVICE_UNREACHABLE, "fake printer is offline");
    return true;
}

static FakeFile *find_file(FakePrinter *p, Str name) {
    list_for(FakeFile, f, &p->files) if (str_eq(f->name, name)) return f;
    return nullptr;
}

// ---- the printer interface ------------------------------------------------------------------------------------------

static bool fake_op_status(Printer *base, Arena *a, DeviceStatus *out, Err *err) {
    FakePrinter *p = (FakePrinter *)base;
    lock(&p->mutex);
    bool ok = gate(p, a, FAKE_STATUS, err);
    if (ok) type_copy(a, &T_DEVICE_STATUS, out, &p->status);
    unlock(&p->mutex);
    return ok;
}

static bool fake_op_upload(Printer *base, Arena *a, Str name, Str data, Cancel *cancel, Err *err) {
    FakePrinter *p = (FakePrinter *)base;
    lock(&p->mutex);
    p->entered++;
    while (p->hold && !cancel_fired(cancel)) cond_wait_ms(&p->released, &p->mutex, cancel ? 10 : -1);
    bool ok =
        !cancel_fired(cancel) ? gate(p, a, FAKE_UPLOAD, err) : fail(a, err, DEVICE_OTHER, "`upload` was cancelled");
    if (ok) {
        Str copy = str_dup(p->arena, name);
        list_push(p->arena, &p->commands, str_fmt(p->arena, "upload %.*s", STR_ARG(name)));
        list_push(p->arena, &p->uploads, copy);
        FakeFile *f = find_file(p, name);
        if (!f) {
            list_push(p->arena, &p->files, (FakeFile){.name = copy});
            f = &p->files.items[p->files.len - 1];
        }
        free(f->data);
        f->data = xmalloc(data.len + 1);
        if (data.len) memcpy(f->data, data.ptr, data.len);
        f->len = data.len;
    }
    unlock(&p->mutex);
    return ok;
}

static const char *state_name(PrinterState s) { // as Rust's {:?}
    static const char *const names[] = {"Offline", "Idle",     "Preparing", "Printing",
                                        "Paused",  "Finished", "Error",     "Busy"};
    return (size_t)s < COUNT_OF(names) ? names[s] : "?";
}

static bool start_locked(FakePrinter *p, Arena *a, Str name, StartOptions opts, Err *err) {
    if (!gate(p, a, FAKE_START, err)) return false;
    if (!find_file(p, name))
        return fail(a, err, DEVICE_REFUSED, "`%.*s` was not uploaded to the printer", STR_ARG(name));
    if (!status_accepts_job(&p->status))
        return fail(a, err, DEVICE_REFUSED, "printer is %s, not ready for a job", state_name(p->status.state));
    Str file = str_dup(p->arena, name);
    list_push(p->arena, &p->commands, str_fmt(p->arena, "start %.*s", STR_ARG(name)));
    list_push(p->arena, &p->starts, (FakeStart){file, opts.level_bed});
    p->prepare_done = p->print_done = 0;
    DeviceStatus *s = &p->status;
    const FakeConfig *c = &p->config;
    s->state = PRINTER_PREPARING;
    s->job_file = file;
    s->progress = SOME(OptF32, 0.0f);
    s->layer = SOME(OptU32, 0);
    s->total_layers = SOME(OptU32, c->total_layers);
    s->remaining_s = SOME(OptU32, (MAX(c->prepare_ticks, 1) + MAX(c->print_ticks, 1)) * c->seconds_per_tick);
    s->message = STR_NONE;
    publish(p);
    return true;
}

static bool fake_op_start(Printer *base, Arena *a, Str name, StartOptions opts, Err *err) {
    FakePrinter *p = (FakePrinter *)base;
    lock(&p->mutex);
    bool ok = start_locked(p, a, name, opts, err);
    unlock(&p->mutex);
    return ok;
}

static bool change_locked(FakePrinter *p, Arena *a, FakeOp op, Err *err) {
    if (!gate(p, a, op, err)) return false;
    DeviceStatus *s = &p->status;
    if (op == FAKE_PAUSE) {
        if (s->state != PRINTER_PRINTING) return fail(a, err, DEVICE_REFUSED, "nothing is printing");
        list_push(p->arena, &p->commands, S("pause"));
        s->state = PRINTER_PAUSED;
    } else if (op == FAKE_RESUME) {
        if (s->state != PRINTER_PAUSED) return fail(a, err, DEVICE_REFUSED, "nothing is paused");
        list_push(p->arena, &p->commands, S("resume"));
        s->state = PRINTER_PRINTING;
    } else {
        if (s->state != PRINTER_PREPARING && s->state != PRINTER_PRINTING && s->state != PRINTER_PAUSED)
            return fail(a, err, DEVICE_REFUSED, "no job to stop");
        list_push(p->arena, &p->commands, S("stop"));
        s->state = PRINTER_IDLE;
        clear_job(p);
        s->nozzle_c = s->bed_c = SOME(OptF32, AMBIENT_C);
        s->message = S("stopped");
    }
    publish(p);
    return true;
}

static bool change(Printer *base, Arena *a, FakeOp op, Err *err) {
    FakePrinter *p = (FakePrinter *)base;
    lock(&p->mutex);
    bool ok = change_locked(p, a, op, err);
    unlock(&p->mutex);
    return ok;
}
static bool fake_op_pause(Printer *p, Arena *a, Err *err) { return change(p, a, FAKE_PAUSE, err); }
static bool fake_op_resume(Printer *p, Arena *a, Err *err) { return change(p, a, FAKE_RESUME, err); }
static bool fake_op_stop(Printer *p, Arena *a, Err *err) { return change(p, a, FAKE_STOP, err); }

static bool fake_op_snapshot(Printer *base, Arena *a, Str *jpeg, Err *err) {
    FakePrinter *p = (FakePrinter *)base;
    lock(&p->mutex);
    bool ok = gate(p, a, FAKE_SNAPSHOT, err);
    unlock(&p->mutex);
    return ok && fail(a, err, DEVICE_UNSUPPORTED, "this printer has no camera the server can read");
}

static void fake_op_free(Printer *base) {
    FakePrinter *p = (FakePrinter *)base;
    cancel_fire(p->stop);
    thread_join(p->ticker);
    cancel_unref(p->stop);
    topic_free(p->base.updates);
    list_for(FakeFile, f, &p->files) free(f->data);
    pthread_cond_destroy(&p->released);
    pthread_mutex_destroy(&p->mutex);
    arena_free(p->arena);
    free(p);
}

static const PrinterOps fake_ops = {.status = fake_op_status,
                                    .upload = fake_op_upload,
                                    .start = fake_op_start,
                                    .pause = fake_op_pause,
                                    .resume = fake_op_resume,
                                    .stop = fake_op_stop,
                                    .snapshot = fake_op_snapshot,
                                    .free = fake_op_free};

// ---- driving and inspecting it --------------------------------------------------------------------------------------

static void run_ticker(void *arg) {
    FakePrinter *p = arg;
    while (!cancel_wait(p->stop, (int64_t)MIN(p->config.auto_tick_ms, (uint64_t)INT32_MAX))) fake_advance(p, 1);
}

FakePrinter *fake_printer_new(Str id, Str name, const FakeConfig *config) {
    FakeConfig c = config ? *config : fake_config_default();
    FakePrinter *p = xmalloc(sizeof *p);
    p->arena = arena_new();
    Arena *a = p->arena;
    p->config = c;
    p->config.model = str_dup(a, c.model);
    p->config.preset_family = str_dup(a, c.preset_family);
    p->config.materials = (StrList){};
    list_for(Str, m, &c.materials) list_push(a, &p->config.materials, str_dup(a, *m));

    p->base.ops = &fake_ops;
    atomic_init(&p->base.refs, 1);
    p->base.updates = topic_new(1024);
    p->base.info = (DeviceInfo){.id = str_dup(a, id),
                                .kind = DEVICE_PRINTER,
                                .driver = S("fake"),
                                .name = str_dup(a, name),
                                .model = p->config.model};
    p->base.profile = (PrinterProfile){.bed_mm = {c.bed_mm[0], c.bed_mm[1], c.bed_mm[2]},
                                       .nozzle_mm = c.nozzle_mm,
                                       .preset_family = p->config.preset_family,
                                       .materials = p->config.materials};
    mutex_init(&p->mutex);
    cond_init(&p->released);
    p->status = status_offline(p->base.info.id);
    p->status.state = PRINTER_IDLE;
    p->status.nozzle_c = p->status.bed_c = SOME(OptF32, AMBIENT_C);
    p->stop = cancel_new();
    if (c.auto_tick_ms) p->ticker = thread_start("fake-tick", run_ticker, p);
    return p;
}

void fake_advance(FakePrinter *p, uint32_t ticks) {
    for (uint32_t i = 0; i < ticks; i++) {
        lock(&p->mutex);
        if (tick(p)) publish(p);
        unlock(&p->mutex);
    }
}

uint32_t fake_run_to_end(FakePrinter *p, uint32_t max_ticks) {
    uint32_t ran = 0;
    for (; ran < max_ticks; ran++) {
        lock(&p->mutex);
        bool running = p->status.state == PRINTER_PREPARING || p->status.state == PRINTER_PRINTING;
        unlock(&p->mutex);
        if (!running) break;
        fake_advance(p, 1);
    }
    return ran;
}

void fake_fail(FakePrinter *p, Str message) {
    lock(&p->mutex);
    p->status.state = PRINTER_ERROR;
    p->status.message = str_dup(p->arena, message);
    p->status.remaining_s = (OptU32){};
    p->prepare_done = p->print_done = 0;
    publish(p);
    unlock(&p->mutex);
}

void fake_set_state(FakePrinter *p, PrinterState state) {
    lock(&p->mutex);
    DeviceStatus *s = &p->status;
    s->state = state;
    if (state == PRINTER_IDLE || state == PRINTER_OFFLINE) {
        clear_job(p);
    } else if ((state == PRINTER_PRINTING || state == PRINTER_PREPARING || state == PRINTER_PAUSED) &&
               !s->progress.has) {
        s->progress = SOME(OptF32, 0.0f);
        s->layer = SOME(OptU32, 0);
        s->total_layers = SOME(OptU32, p->config.total_layers);
    }
    s->message = state == PRINTER_ERROR ? S("error") : STR_NONE;
    publish(p);
    unlock(&p->mutex);
}

void fake_set_status(FakePrinter *p, const DeviceStatus *s) {
    lock(&p->mutex);
    type_copy(p->arena, &T_DEVICE_STATUS, &p->status, s);
    printer_send_update(&p->base, &p->status);
    unlock(&p->mutex);
}

void fake_inject_error(FakePrinter *p, FakeOp op, DeviceErr kind, Str detail) {
    lock(&p->mutex);
    if ((int)op < OPS) list_push(p->arena, &p->injected, (Injected){op, kind, str_dup(p->arena, detail)});
    unlock(&p->mutex);
}

void fake_hold_uploads(FakePrinter *p, bool hold) {
    lock(&p->mutex);
    p->hold = hold;
    cond_wake(&p->released);
    unlock(&p->mutex);
}

int fake_uploads_entered(FakePrinter *p) {
    lock(&p->mutex);
    int n = p->entered;
    unlock(&p->mutex);
    return n;
}

void fake_uploaded(FakePrinter *p, Arena *a, StrList *names) {
    *names = (StrList){};
    lock(&p->mutex);
    list_for(Str, s, &p->uploads) list_push(a, names, str_dup(a, *s));
    unlock(&p->mutex);
}

Str fake_file(FakePrinter *p, Arena *a, Str name) {
    lock(&p->mutex);
    FakeFile *f = find_file(p, name);
    Str out = f ? str_dup(a, (Str){f->data, f->len}) : STR_NONE;
    unlock(&p->mutex);
    return out;
}

void fake_commands(FakePrinter *p, Arena *a, StrList *out) {
    *out = (StrList){};
    lock(&p->mutex);
    list_for(Str, s, &p->commands) list_push(a, out, str_dup(a, *s));
    unlock(&p->mutex);
}

void fake_status(FakePrinter *p, Arena *a, DeviceStatus *out) {
    lock(&p->mutex);
    type_copy(a, &T_DEVICE_STATUS, out, &p->status);
    unlock(&p->mutex);
}

void fake_starts(FakePrinter *p, Arena *a, FakeStartList *out) {
    *out = (FakeStartList){};
    lock(&p->mutex);
    list_for(FakeStart, s, &p->starts) list_push(a, out, (FakeStart){str_dup(a, s->file), s->level_bed});
    unlock(&p->mutex);
}

// ---- the driver -----------------------------------------------------------------------------------------------------

typedef struct DriverConfig {
    Str model;
    float bed_mm[3];
    float nozzle_mm;
    Str preset_family;
    StrList materials;
    uint32_t prepare_ticks, print_ticks, total_layers, seconds_per_tick;
    float nozzle_target_c, bed_target_c;
    OptU64 auto_tick_ms;
    bool unreachable;
} DriverConfig;

static const Type T_BED = TYPE_FIXED(T_F32, 3, sizeof(float));
#define OPTIONAL(member, type) FIELD_F(DriverConfig, member, type, F_DEFAULT)
static const Field driver_config_fields[] = {
    OPTIONAL(model, T_STR),
    OPTIONAL(bed_mm, T_BED),
    OPTIONAL(nozzle_mm, T_F32),
    OPTIONAL(preset_family, T_STR),
    OPTIONAL(materials, T_STR_LIST),
    OPTIONAL(prepare_ticks, T_U32),
    OPTIONAL(print_ticks, T_U32),
    OPTIONAL(total_layers, T_U32),
    OPTIONAL(seconds_per_tick, T_U32),
    OPTIONAL(nozzle_target_c, T_F32),
    OPTIONAL(bed_target_c, T_F32),
    OPTIONAL(auto_tick_ms, T_OPT_U64),
    OPTIONAL(unreachable, T_BOOL),
    FIELDS_END,
};
static const Type T_DRIVER_CONFIG = TYPE_STRUCT(DriverConfig, driver_config_fields);

static Printer *fake_connect(Driver *driver, Arena *a, DeviceId id, Str name, const Json *config, Err *err) {
    FakeConfig c = fake_config_default();
    DriverConfig parsed = {c.model,
                           {c.bed_mm[0], c.bed_mm[1], c.bed_mm[2]},
                           c.nozzle_mm,
                           c.preset_family,
                           c.materials,
                           c.prepare_ticks,
                           c.print_ticks,
                           c.total_layers,
                           c.seconds_per_tick,
                           c.nozzle_target_c,
                           c.bed_target_c,
                           {},
                           false};
    if (config && config->type != J_NULL) {
        Err bad = {};
        // A list is not read field by field here, as serde does not with a flattened struct.
        if (config->type == J_ARR) fail(a, &bad, 0, "invalid type: sequence, expected struct DriverConfig");
        if (config->type == J_ARR || !type_read(a, &T_DRIVER_CONFIG, config, &parsed, &bad)) {
            fail(a, err, DEVICE_REFUSED, "bad fake printer config: %.*s", STR_ARG(bad.msg));
            return nullptr;
        }
    }
    if (parsed.unreachable) {
        fail(a, err, DEVICE_UNREACHABLE, "fake printer is switched off");
        return nullptr;
    }
    c = (FakeConfig){.model = parsed.model,
                     .bed_mm = {parsed.bed_mm[0], parsed.bed_mm[1], parsed.bed_mm[2]},
                     .nozzle_mm = parsed.nozzle_mm,
                     .preset_family = parsed.preset_family,
                     .materials = parsed.materials,
                     .prepare_ticks = parsed.prepare_ticks,
                     .print_ticks = parsed.print_ticks,
                     .total_layers = parsed.total_layers,
                     .seconds_per_tick = parsed.seconds_per_tick,
                     .nozzle_target_c = parsed.nozzle_target_c,
                     .bed_target_c = parsed.bed_target_c,
                     .auto_tick_ms = parsed.auto_tick_ms.has ? parsed.auto_tick_ms.v : 0};
    return &fake_printer_new(id, name, &c)->base;
}

static void fake_driver_free(Driver *d) { free(d); }

Driver *fake_driver_new(void) {
    Driver *d = xmalloc(sizeof *d);
    *d = (Driver){.id = S("fake"), .connect = fake_connect, .free = fake_driver_free};
    return d;
}
