#include "tools/_core_kit.h"

#include <stdio.h>

// The G-code analysis has its own tests. Here every file passes and weighs the same.
static void accept_all(void *ctx, Arena *a, Str gcode, const PrinterProfile *profile, Str material, GcodeReport *out) {
    out->layers = 100;
    out->time_s = 3600;
    out->filament_g = 12.5F;
    out->max_nozzle_c = 215;
    out->max_bed_c = 60;
    float bounds[6] = {0, 0, 0, 80, 80, 24};
    memcpy(out->bounds_mm, bounds, sizeof bounds);
}

static void write_or_die(Arena *a, Str path, Str data) {
    Err err = {};
    if (!file_write(a, path, data, 0644, &err)) die("kit: %.*s", STR_ARG(err.msg));
}

Str kit_path(Kit *k, const char *name) { return path_join(k->a, k->workspace, str_from(name)); }

Kit *kit_new(void) {
    Arena *a = arena_new();
    Kit *k = NEW(a, Kit);
    k->a = a;
    Err err = {};
    k->dir = path_real(a, temp_dir(a, "tools-kit-"));
    k->workspace = path_join(a, k->dir, S("workspace"));
    if (!make_dirs(a, k->workspace, 0755, &err)) die("kit: %.*s", STR_ARG(err.msg));
    write_or_die(a, kit_path(k, "part.stl"), S("solid part\nendsolid part\n"));
    write_or_die(a, kit_path(k, "part.step"), S("ISO-10303-21;\n"));
    write_or_die(a, kit_path(k, "part.gcode"), S("G28\nG1 X1 Y1 E1\nM104 S0\n"));
    write_or_die(a, kit_path(k, "part.py"), S("result = None\n"));

    k->events = events_open_memory();
    k->blobs = blobs_open(a, path_join(a, k->dir, S("blobs")), &err);
    if (!k->events || !k->blobs) die("kit: %.*s", STR_ARG(err.msg));

    FakeConfig config = fake_config_default();
    config.model = S("Fake CC2");
    config.preset_family = S("elegoo-cc2");
    k->printer = fake_printer_new(S("dev_one"), S("Printer dev_one"), &config);
    ((Printer *)k->printer)->profile.time_lapse = true;
    k->devices = devices_new(0);
    devices_add(k->devices, printer_ref((Printer *)k->printer));

    PrintConfig print = print_config_default();
    print.queue_automation = false;
    print.analyze = accept_all;
    k->printing = print_open(a, k->events, k->blobs, k->devices, &print, &err);
    if (!k->printing) die("kit: %.*s", STR_ARG(err.msg));

    k->world = world_new(path_join(a, k->dir, S("observations.jsonl")));
    k->deps = (ToolDeps){
        .blobs = k->blobs,
        .printing = k->printing,
        .devices = k->devices,
        .world = k->world,
        .feedback_file = path_join(a, k->dir, S("feedback.jsonl")),
        .pictures_dir = path_join(a, k->dir, S("pictures")),
    };
    k->ctx = kit_ctx(k, MODE_PLAN, 0);
    return k;
}

void kit_free(Kit *k) {
    print_close(k->printing);
    devices_free(k->devices);
    printer_unref((Printer *)k->printer);
    world_free(k->world);
    blobs_close(k->blobs);
    events_close(k->events);
    Err err = {};
    if (!remove_tree(k->a, k->dir, &err)) fprintf(stderr, "kit: %.*s\n", STR_ARG(err.msg));
    arena_free(k->a);
}

ToolContext kit_ctx(Kit *k, PermissionMode mode, uint32_t extra) {
    ToolContext ctx = {.permissions = {.mode = mode, .extra = extra}, .deps = &k->deps};
    list_push(k->a, &ctx.roots, k->workspace);
    return ctx;
}

PrintRequest kit_file(Kit *k, const char *title) {
    Err err = {};
    BlobRef gcode;
    Str data = str_fmt(k->a, "G28\n; %s\nG1 Z0.2 F1200\nG1 X10 Y0 E0.4\n", title);
    if (!blob_put(k->a, k->blobs, data, S("part.gcode"), STR_NONE, &gcode, &err)) die("kit: %.*s", STR_ARG(err.msg));
    NewPrintRequest n = {.device_id = S("dev_one"),
                         .title = str_dup(k->a, str_from(title)),
                         .file_name = S("bracket"),
                         .note = S("seeded for a test"),
                         .gcode = gcode,
                         .material = S("PLA"),
                         .preset_family = S("elegoo-cc2")};
    PrintRequest out = {};
    if (!print_file_request(k->printing, k->a, &n, &out, &err)) die("kit: %.*s", STR_ARG(err.msg));
    return out;
}

PrintState kit_state(Kit *k, Str request_id) {
    PrintRequest r = {};
    Err err = {};
    if (!print_get(k->printing, k->a, request_id, &r, &err)) die("kit: %.*s", STR_ARG(err.msg));
    return r.state;
}

HttpRes kit_http(Kit *k, const Router *router, const char *method, const char *target, const char *content_type,
                 Str body) {
    Str path = str_from(target), query = STR_NONE, before, after;
    if (str_cut(path, S("?"), &before, &after)) path = before, query = after;
    HttpReq req = {.a = k->a,
                   .method = str_from(method),
                   .target = str_from(target),
                   .path = path,
                   .query = query,
                   .body = body,
                   .peer = S("127.0.0.1")};
    if (content_type) header_set(k->a, &req.headers, "content-type", str_from(content_type));
    HttpRes res = {.a = k->a, .status = 200};
    router_dispatch(router, &req, &res);
    return res;
}
