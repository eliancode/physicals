#include "_harness.h"

// What the print manager is told about every file, so that no G-code has to pass the real checks.
static void analyze(void *ctx, Arena *a, Str gcode, const PrinterProfile *profile, Str material, GcodeReport *out) {
    out->layers = 10;
    out->filament_g = 5;
    out->time_s = 600;
    out->max_nozzle_c = 220;
    out->max_bed_c = 60;
}

Harness *harness_new(Options options) {
    Arena *a = arena_new();
    Harness *h = NEW(a, Harness);
    h->a = a;
    h->dir = temp_dir(a, "api-test-");
    h->events_path = path_join(a, h->dir, S("events.sqlite"));
    Err err = {};
    h->events = events_open(a, h->events_path, &err);
    h->blobs = blobs_open(a, path_join(a, h->dir, S("blobs")), &err);
    if (!h->events || !h->blobs) die("harness: %.*s", STR_ARG(err.msg));
    h->devices = devices_new(0);
    if (!options.no_printer) {
        Str id = str_from(options.id ? options.id : "printer1");
        h->printer = fake_printer_new(id, str_from(options.name ? options.name : "Demo printer"), nullptr);
        devices_add(h->devices, (Printer *)h->printer);
    }
    PrintConfig config = print_config_default();
    config.queue_automation = false;
    config.analyze = analyze;
    h->printing = print_open(a, h->events, h->blobs, h->devices, &config, &err);
    if (!h->printing) die("harness: %.*s", STR_ARG(err.msg));
    h->shutdown = cancel_new();
    h->state = (ApiState){.events = h->events,
                          .blobs = h->blobs,
                          .devices = h->devices,
                          .printing = h->printing,
                          .data_dir = h->dir,
                          .version = S("9.9.9-test"),
                          .started = mono_ms(),
                          .shutdown = h->shutdown};
    h->router = router_new(a);
    api_routes(h->router, &h->state);
    return h;
}

void harness_free(Harness *h) {
    print_close(h->printing);
    devices_free(h->devices);
    blobs_close(h->blobs);
    events_close(h->events);
    cancel_unref(h->shutdown);
    Err err = {};
    remove_tree(h->a, h->dir, &err);
    arena_free(h->a);
}

Reply call_full(Harness *h, Call c) {
    Str target = str_from(c.target), path = target, query = STR_NONE;
    if (!str_cut(target, S("?"), &path, &query)) query = STR_NONE;
    HttpReq req = {.a = h->a,
                   .method = str_from(c.method),
                   .target = target,
                   .path = path,
                   .query = query,
                   .body = str_is_some(c.body) && !c.too_big ? c.body : S(""),
                   .body_too_big = c.too_big,
                   .peer = S("127.0.0.1"),
                   .shutdown = h->shutdown};
    if (c.content_type) header_set(h->a, &req.headers, "content-type", str_from(c.content_type));
    if (c.header_name) header_set(h->a, &req.headers, c.header_name, str_from(c.header_value));
    HttpRes res = {.a = h->a, .status = 200, .body = S("")};
    router_dispatch(h->router, &req, &res);
    Reply reply = {.status = res.status, .headers = res.headers, .body = res.body};
    Err err = {};
    if (!res.body.len || !json_parse(h->a, res.body, &reply.json, &err)) reply.json = json_null();
    return reply;
}

Reply call(Harness *h, const char *method, const char *target, const char *json) {
    return call_full(h, (Call){.method = method,
                               .target = target,
                               .body = json ? str_from(json) : STR_NONE,
                               .content_type = json ? "application/json" : nullptr});
}

Reply get(Harness *h, const char *target) { return call(h, "GET", target, nullptr); }
Reply post(Harness *h, const char *target, const char *json) { return call(h, "POST", target, json); }

Str field(const Reply *r, const char *path) {
    const Json *v = json_path(&r->json, path);
    if (!v) return STR_NONE;
    if (v->type == J_STR) return v->s;
    static Arena *texts; // the tests are one thread when they look at replies
    if (!texts) texts = arena_new();
    return json_text(texts, v);
}

BlobRef put(Harness *h, Str data) {
    BlobRef ref = {};
    Err err = {};
    if (!blob_put(h->a, h->blobs, data, STR_NONE, STR_NONE, &ref, &err)) die("put: %.*s", STR_ARG(err.msg));
    return ref;
}

Str seed(Harness *h) {
    NewPrintRequest n = {.device_id = ((Printer *)h->printer)->info.id,
                         .title = S("bracket"),
                         .file_name = S("bracket"),
                         .note = S(""),
                         .gcode = put(h, S("G28\nG1 X1 Y1\n")),
                         .material = S("PLA"),
                         .preset_family = S("fake"),
                         .spool_id = STR_NONE};
    PrintRequest out = {};
    Err err = {};
    if (!print_file_request(h->printing, h->a, &n, &out, &err)) die("seed: %.*s", STR_ARG(err.msg));
    return str_dup(h->a, out.id);
}

void log_rows(Harness *h, int count) {
    Event *events = NEW_N(h->a, Event, count);
    for (int i = 0; i < count; i++)
        events[i] = (Event){.type = EVENT_SERVER_STARTED, .server_started = {.version = str_fmt(h->a, "%d", i)}};
    Err err = {};
    if (!events_append(h->a, h->events, (StreamId){STREAM_SERVER, S("")}, events, (size_t)count, nullptr, &err))
        die("append: %.*s", STR_ARG(err.msg));
}
