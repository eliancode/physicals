// What the queue and a running print look like right now, as `queue_status` and the cards show them, and what the
// tools about print requests share.
#include "tools/internal.h"

#include <math.h>

#define COMPONENT "tools"

enum { STATUS_WAIT_MS = 3000 }; // how long to wait for a printer's status before calling it unreachable

Str local_time_text(Arena *a, Ts ts) { return time_local(a, ts, "%Y-%m-%dT%H:%M:%S%:z"); }

bool parse_time(Str text, Ts *out) { return time_parse_rfc3339(str_trim(text), out); }

static Json text_of(Arena *a, Str s) { return json_from_str(str_dup(a, s)); }

// What the agent sees of a request: the facts, not the blob plumbing.
Json request_view(Arena *a, const PrintRequest *r) {
    Json v = json_obj();
    json_set(a, &v, "request_id", text_of(a, r->id));
    json_set(a, &v, "title", text_of(a, r->title));
    json_set(a, &v, "state", json_lit(print_state_name(r->state)));
    json_set(a, &v, "device_id", text_of(a, r->device_id));
    json_set(a, &v, "material", text_of(a, r->summary.material));
    json_set(a, &v, "weight_g", json_from_f64((double)r->summary.weight_g));
    json_set(a, &v, "time_s", json_from_u64(r->summary.time_s));
    json_set(a, &v, "layers", json_from_u64(r->summary.layers));
    json_set(a, &v, "reason", text_of(a, r->reason));
    json_set(a, &v, "time_lapse", json_from_bool(r->time_lapse));
    return v;
}

void queue_places(Arena *a, const PrintRequestList *queue, SizeList *out) {
    *out = (SizeList){};
    if (!queue->len) return;
    Index *printers = index_new(a, 8);
    size_t *counts = arena_array(a, queue->len, sizeof *counts), known = 0;
    list_for(const PrintRequest, r, queue) {
        size_t printer;
        if (!index_get(printers, r->device_id, &printer)) {
            printer = known++;
            index_put(printers, r->device_id, printer);
        }
        list_push(a, out, ++counts[printer]);
    }
}

// ---- asking a printer, but not for ever
// ------------------------------------------------------------------------------

// Shared by the caller and the thread that asks; whoever lets go last frees it.
typedef struct Ask {
    Mutex mutex;
    Cond answered;
    int holders;
    bool done, ok;
    Printer *printer;
    Arena *arena;
    DeviceStatus status;
} Ask;

static void ask_release(Ask *ask) {
    lock(&ask->mutex);
    bool last = --ask->holders == 0;
    unlock(&ask->mutex);
    if (!last) return;
    printer_unref(ask->printer);
    arena_free(ask->arena);
    pthread_cond_destroy(&ask->answered);
    pthread_mutex_destroy(&ask->mutex);
    free(ask);
}

static void ask_printer(void *arg) {
    Ask *ask = arg;
    DeviceStatus status = {};
    Err err = {};
    bool ok = printer_status(ask->printer, ask->arena, &status, &err);
    lock(&ask->mutex);
    ask->status = status;
    ask->ok = ok;
    ask->done = true;
    cond_wake(&ask->answered);
    unlock(&ask->mutex);
    ask_release(ask);
}

bool status_within(Arena *a, Printer *p, DeviceStatus *out) {
    Ask *ask = xmalloc(sizeof *ask);
    mutex_init(&ask->mutex);
    cond_init(&ask->answered);
    ask->holders = 2;
    ask->printer = printer_ref(p);
    ask->arena = arena_new();
    thread_detach(thread_start("status", ask_printer, ask));

    int64_t deadline = mono_ms() + STATUS_WAIT_MS;
    lock(&ask->mutex);
    for (int64_t left = STATUS_WAIT_MS; !ask->done && left > 0; left = deadline - mono_ms())
        cond_wait_ms(&ask->answered, &ask->mutex, left);
    bool ok = ask->done && ask->ok;
    if (ok) type_copy(a, &T_DEVICE_STATUS, out, &ask->status);
    unlock(&ask->mutex);
    ask_release(ask);
    return ok;
}

// ---- the queue and the running print
// ---------------------------------------------------------------------------------

// `now`, the printers, what is printing, and the queue in print order with scheduled starts.
bool queue_snapshot(Arena *a, PrintManager *m, Devices *d, Json *out, Err *err) {
    QueueView view = {};
    print_queue(m, a, &view);
    SizeList places;
    queue_places(a, &view.queue, &places);

    Json queue = json_arr();
    for (size_t i = 0; i < view.queue.len; i++) {
        const PrintRequest *r = &view.queue.items[i];
        Json v = request_view(a, r);
        json_set(a, &v, "position", json_from_u64(places.items[i]));
        json_set(a, &v, "printer_file", json_from_str(printer_file(a, r)));
        json_set(a, &v, "on_printer", json_from_bool(strlist_has(&view.on_printer, r->id)));
        list_for(const ScheduledStart, s, &view.scheduled) if (str_eq(s->request_id, r->id)) {
            json_set(a, &v, "scheduled_for", json_from_str(local_time_text(a, s->at)));
            break;
        }
        json_push(a, &queue, v);
    }

    Json printers = json_arr();
    PrinterRefs refs = {};
    devices_list(d, a, &refs);
    list_for(Printer *, p, &refs) {
        DeviceStatus status = {};
        const char *state = "offline";
        if (status_within(a, *p, &status)) state = enum_name(&T_PRINTER_STATE, (int)status.state);
        Json v = json_obj();
        json_set(a, &v, "device_id", text_of(a, (*p)->info.id));
        json_set(a, &v, "name", text_of(a, (*p)->info.name));
        json_set(a, &v, "state", json_lit(state));
        json_push(a, &printers, v);
    }
    printer_refs_free(&refs);

    Json printing = json_arr();
    list_for(const PrintRequest, r, &view.active) json_push(a, &printing, request_view(a, r));

    *out = json_obj();
    json_set(a, out, "now", json_from_str(local_time_text(a, now_ms())));
    json_set(a, out, "printers", printers);
    json_set(a, out, "printing", printing);
    json_set(a, out, "queue", queue);
    return true;
}

static Json u32_or_null(OptU32 v) { return v.has ? json_from_u64(v.v) : json_null(); }

// `p * 100.0).round() as u32`: nothing below 0 and nothing that is no number.
static uint32_t percent_of(float progress) {
    float percent = roundf(progress * 100.0F);
    if (!(percent > 0)) return 0;
    return percent >= 4294967296.0F ? UINT32_MAX : (uint32_t)percent;
}

// The job on a printer as its own screen shows it: percentage, layer, time left. `file` is null when there is none. The
// request's facts and the viewer's layers are there when the server has the file, also for one a person started again
// on the printer's screen.
bool print_now(Arena *a, PrintManager *m, Printer *p, Json *out, Err *err) {
    Json viewer = json_obj();
    json_set(a, &viewer, "kind", json_lit("print"));
    *out = json_obj();
    json_set(a, out, "viewer", viewer);
    json_set(a, out, "device_id", text_of(a, p->info.id));
    json_set(a, out, "printer", text_of(a, p->info.name));
    json_set(a, out, "state", json_lit("offline"));
    json_set(a, out, "file", json_null());
    json_set(a, out, "at", json_from_str(local_time_text(a, now_ms())));

    DeviceStatus status = {};
    if (!status_within(a, p, &status)) return true;
    bool stopped = status.state == PRINTER_FINISHED && status.job_cancelled;
    json_set(a, out, "state", json_lit(stopped ? "stopped" : enum_name(&T_PRINTER_STATE, (int)status.state)));
    if (!str_is_some(status.job_file)) return true;
    Str file = str_from_pos(status.job_file, (size_t)(str_rfind_char(status.job_file, '/') + 1));

    PrintRequest request = {};
    bool known = print_request_of_file(m, a, p->info.id, file, &request);
    // Not every printer says how many layers there are; the G-code does.
    OptU32 total = status.total_layers;
    if (!total.has || !total.v) total = known ? SOME(OptU32, request.summary.layers) : (OptU32){};
    bool done = status.state == PRINTER_FINISHED && !stopped;

    json_set(a, out, "file", text_of(a, file));
    json_set(a, out, "percent",
             done                  ? json_from_u64(100)
             : status.progress.has ? json_from_u64(percent_of(status.progress.v))
                                   : json_null());
    json_set(a, out, "layer", u32_or_null(done ? total : status.layer));
    json_set(a, out, "total_layers", u32_or_null(total));
    json_set(a, out, "remaining_s", done ? json_from_u64(0) : u32_or_null(status.remaining_s));
    if (!known) return true;
    json_set(a, out, "title", text_of(a, request.title));
    json_set(a, out, "request_id", text_of(a, request.id));
    json_set(a, out, "request_state", json_lit(print_state_name(request.state)));
    Json args = json_obj();
    json_set(a, &args, "kind", json_lit("gcode"));
    json_set(a, &args, "sha256", text_of(a, request.gcode.sha256));
    Json layers = json_obj();
    json_set(a, &layers, "kind", json_lit("print"));
    json_set(a, &layers, "data_tool", json_lit("preview_data"));
    json_set(a, &layers, "args", args);
    json_set(a, out, "viewer", layers);
    return true;
}

// ---- what the print tools share
// --------------------------------------------------------------------------------------

bool print_tool_error(Arena *a, const char *what, const Err *cause, Err *err) {
    if (cause->kind == PRINT_REFUSED)
        return fail(a, err, TOOL_FAILED, "%s was refused: %.*s. Nothing was printed.", what, STR_ARG(cause->msg));
    if (cause->kind == PRINT_NOT_FOUND)
        return fail(a, err, TOOL_INVALID, "There is no such thing: %.*s. Check the id with `queue_status`.",
                    STR_ARG(cause->msg));
    return fail(a, err, TOOL_FAILED, "%s failed: %.*s", what, STR_ARG(cause->msg));
}

bool request_or_explain(Arena *a, PrintManager *m, Str id, PrintRequest *out, Err *err) {
    Err cause = {};
    if (print_get(m, a, id, out, &cause)) return true;
    if (cause.kind != PRINT_NOT_FOUND) return print_tool_error(a, "Reading the request", &cause, err);
    return fail(a, err, TOOL_INVALID,
                "There is no print request `%.*s`. Use the `request_id` that `file_print_request` returned, or "
                "`queue_status` to list them.",
                STR_ARG(id));
}

bool place_of(Arena *a, PrintManager *m, Str id, OptU32 *place, Err *err) {
    QueueView view = {};
    print_queue(m, a, &view);
    SizeList places;
    queue_places(a, &view.queue, &places);
    *place = (OptU32){};
    for (size_t i = 0; i < places.len && !place->has; i++) // one place for each queued request
        if (str_eq(view.queue.items[i].id, id)) *place = SOME(OptU32, (uint32_t)places.items[i]);
    return true;
}

static Str known_ids(Arena *a, const PrinterRefs *printers) {
    Buf b = {};
    list_for(Printer *, p, printers) {
        if (b.len) buf_str(&b, S(", "));
        buf_fmt(&b, "%.*s (%.*s)", STR_ARG((*p)->info.id), STR_ARG((*p)->info.name));
    }
    if (!b.len) buf_str(&b, S("none"));
    return buf_take(&b, a);
}

Printer *pick_device(Arena *a, Devices *d, Str device_id, const char *purpose, Err *err) {
    PrinterRefs refs = {};
    devices_list(d, a, &refs);
    Printer *found = nullptr;
    if (str_is_some(device_id) && str_trim(device_id).len) {
        found = devices_get(d, str_trim(device_id));
        if (!found) {
            Str known = known_ids(a, &refs);
            fail(a, err, TOOL_INVALID,
                 "There is no printer with id `%.*s`. Known printers: %.*s. Call `list_devices` to see them.",
                 STR_ARG(device_id), STR_ARG(known));
        }
    } else if (refs.len == 1) {
        found = printer_ref(refs.items[0]);
    } else if (!refs.len) {
        fail(a, err, TOOL_FAILED, "No printers are registered, so %s.", purpose);
    } else {
        Str known = known_ids(a, &refs);
        fail(a, err, TOOL_INVALID,
             "There are several printers, so say which one with `device_id`. Known printers: %.*s.", STR_ARG(known));
    }
    printer_refs_free(&refs);
    return found;
}
