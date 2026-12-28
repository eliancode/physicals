// Read-only device tools: printers, their live status, a camera photo, and filament.
#include "base/hash.h"
#include "tools/internal.h"

#define LIST_DEVICES_DESCRIPTION                                                                                       \
    "List the 3D printers this server controls. Read-only; it never changes anything. Call it first when you "         \
    "need a `device_id` (you need one to request a print). For each printer you get: `device_id`, `name`, "            \
    "`model`, `state` (offline, idle, preparing, printing, paused, finished, error or busy), `preset_family` "         \
    "(the slicer preset family to use for it, pass it to `slice_model`), the `materials` it supports, its "            \
    "`build_volume_mm` (the largest part that fits, x/y/z in millimetres), and the `loaded_spool` (the filament "      \
    "in it, or null). A printer that is `printing` is busy: you can still file a request for it, it will wait in "     \
    "the queue. Use `printer_status` for full detail on one printer."
#define LIST_DEVICES_SCHEMA "{\"type\": \"object\", \"properties\": {}, \"additionalProperties\": false}"
#define PRINTER_STATUS_DESCRIPTION                                                                                     \
    "Read the live status of one printer. Read-only. Returns `state` (offline, idle, preparing, printing, "            \
    "paused, finished, error or busy), `progress` (0 to 1 while a job runs), current and total layer, "                \
    "`remaining_s` (seconds left), nozzle and bed temperatures in degrees Celsius, the file being printed, any "       \
    "message from the printer (such as an error), what the printer can do (build volume, nozzle size, materials, "     \
    "preset family) and the `loaded_spool`. `device_id` comes from `list_devices`. If there is only one printer "      \
    "you may leave `device_id` out. Whether the print bed is clear is NOT something the printer reports; a "           \
    "person judges that, so never assume it."
#define PRINTER_STATUS_SCHEMA                                                                                          \
    "{\"type\": \"object\", \"properties\": {\"device_id\": {\"type\": \"string\", \"description\": \"The "            \
    "printer's id from `list_devices`, such as `dev_...`. Optional when there is exactly one printer.\"}}}"
#define PRINTER_SNAPSHOT_DESCRIPTION                                                                                   \
    "Take one still photo with a printer's built-in camera and return it as an image. Read-only, but a camera "        \
    "sees the person's room, so the person is asked to approve every call: call it only when you need to look "        \
    "(is the first layer sticking, did the part come off, is something wrong with the print), never for routine "      \
    "polling. The camera shows the print bed from the side, 640x360. It cannot tell you whether the bed is clear "     \
    "for a new print: a person judges that, so never assume it from a photo. `device_id` comes from "                  \
    "`list_devices`; leave it out if there is only one printer. If it fails, the printer's camera may be off or "      \
    "unreachable: use `printer_status` instead and tell the person."
#define PRINTER_SNAPSHOT_SCHEMA                                                                                        \
    "{\"type\": \"object\", \"properties\": {\"device_id\": {\"type\": \"string\", \"description\": \"The "            \
    "printer's id from `list_devices`, such as `dev_...`. Optional when there is exactly one printer.\"}}}"
#define LIST_FILAMENT_DESCRIPTION                                                                                      \
    "List the filament spools the person has registered. Read-only. Each spool has an `id` (pass it as "               \
    "`spool_id` in `file_print_request` to say which spool the print expects), `material` (PLA, PETG, ...), "          \
    "`color`, `brand`, `remaining_g` (estimated grams left), and `loaded_in` (the printer it is in now, or null "      \
    "if it is on the shelf). Use this to choose a `material` that is actually available, and to check that "           \
    "enough filament is left for the print (the sliced weight is in the slice result). Use `add_spool`, "              \
    "`load_spool` and `remove_spool` to update the records when the person changes spools, `spool_history` for "       \
    "how a balance came about, and `set_spool_weight` when the person says what is really left."
#define LIST_FILAMENT_SCHEMA "{\"type\": \"object\", \"properties\": {}, \"additionalProperties\": false}"

typedef struct StatusInput {
    Str device_id; // optional
} StatusInput;
static const Field status_fields[] = {FIELD(StatusInput, device_id, T_OPT_STR), FIELDS_END};
static const Type T_STATUS_INPUT = TYPE_STRUCT(StatusInput, status_fields);

// One printer: what it is, what it can print, what it is doing now and which spool is in it.
static Json device_view(Arena *a, Printer *p, const SpoolList *spools, bool full) {
    PrinterProfile profile;
    printer_profile(p, a, &profile);
    DeviceStatus s;
    Err e = {};
    Json status = json_obj();
    if (printer_status(p, a, &s, &e)) {
        status = type_to_json(a, &T_DEVICE_STATUS, &s);
    } else {
        json_set(a, &status, "state", json_lit("offline"));
        json_set(a, &status, "error", json_from_str(device_error_text(a, &e)));
    }
    Json loaded = json_null();
    list_for(Spool, spool, spools) {
        if (str_is_some(spool->loaded_in) && str_eq(spool->loaded_in, p->info.id)) {
            loaded = type_to_json(a, &T_SPOOL, spool);
            break;
        }
    }
    Json materials = json_arr();
    list_for(Str, m, &profile.materials) json_push(a, &materials, json_from_str(*m));
    Json volume = json_obj();
    json_set(a, &volume, "x", json_from_f64(profile.bed_mm[0]));
    json_set(a, &volume, "y", json_from_f64(profile.bed_mm[1]));
    json_set(a, &volume, "z", json_from_f64(profile.bed_mm[2]));

    // The texts are copied: the printer may be gone before the result is written.
    Json v = json_obj();
    json_set(a, &v, "device_id", json_from_str(str_dup(a, p->info.id)));
    json_set(a, &v, "name", json_from_str(str_dup(a, p->info.name)));
    json_set(a, &v, "model", json_from_str(str_dup(a, p->info.model)));
    const Json *state = json_get(&status, "state");
    json_set(a, &v, "state", state ? *state : json_null());
    json_set(a, &v, "preset_family", json_from_str(profile.preset_family));
    json_set(a, &v, "materials", materials);
    json_set(a, &v, "can_record_time_lapse", json_from_bool(profile.time_lapse));
    json_set(a, &v, "build_volume_mm", volume);
    json_set(a, &v, "loaded_spool", loaded);
    if (full) {
        json_set(a, &v, "driver", json_from_str(str_dup(a, p->info.driver)));
        json_set(a, &v, "nozzle_diameter_mm", json_from_f64(profile.nozzle_mm));
        json_set(a, &v, "status", status);
    } else {
        const Json *progress = json_get(&status, "progress");
        if (progress && progress->type != J_NULL) json_set(a, &v, "progress", *progress);
    }
    return v;
}

// Printers are asked at the same time, so one that does not answer does not make the others wait.
typedef struct ViewJob {
    Arena *a;
    Printer *p;
    const SpoolList *spools;
    Json view;
} ViewJob;

static void view_job(void *arg) {
    ViewJob *job = arg;
    job->view = device_view(job->a, job->p, job->spools, false);
}

static bool list_devices_call(const ToolContext *ctx, Arena *a, const Json *input, Json *out, Err *err) {
    SpoolList spools = {};
    print_spools(ctx->deps->printing, a, &spools);
    PrinterRefs printers = {};
    devices_list(ctx->deps->devices, a, &printers);
    ViewJob *jobs = NEW_N(a, ViewJob, printers.len);
    Thread **threads = NEW_N(a, Thread *, printers.len);
    for (size_t i = 0; i < printers.len; i++) {
        jobs[i] = (ViewJob){.a = arena_new(), .p = printers.items[i], .spools = &spools};
        threads[i] = thread_start("list-devices", view_job, &jobs[i]);
    }
    Json views = json_arr();
    for (size_t i = 0; i < printers.len; i++) {
        thread_join(threads[i]);
        json_push(a, &views, json_copy(a, &jobs[i].view));
        arena_free(jobs[i].a);
    }
    printer_refs_free(&printers);

    Json viewer = json_obj();
    json_set(a, &viewer, "kind", json_lit("printer"));
    *out = json_obj();
    json_set(a, out, "viewer", viewer);
    json_set(a, out, "count", json_from_u64(views.arr.len));
    json_set(a, out, "devices", views);
    json_set(a, out, "note",
             json_lit(views.arr.len == 0
                          ? "No printers are registered. Tell the person; you cannot file a print request without one."
                          : ""));
    return true;
}

static bool printer_status_call(const ToolContext *ctx, Arena *a, const Json *input, Json *out, Err *err) {
    StatusInput in = {};
    if (!tool_input(a, "printer_status", &T_STATUS_INPUT, input, &in, err)) return false;
    Printer *p = pick_device(a, ctx->deps->devices, in.device_id, "there is no status to read", err);
    if (!p) return false;
    SpoolList spools = {};
    print_spools(ctx->deps->printing, a, &spools);
    *out = device_view(a, p, &spools, true);
    printer_unref(p);
    Json viewer = json_obj();
    json_set(a, &viewer, "kind", json_lit("printer"));
    json_set(a, out, "viewer", viewer);
    return true;
}

static bool printer_snapshot_call(const ToolContext *ctx, Arena *a, const Json *input, Json *out, Err *err) {
    StatusInput in = {};
    if (!tool_input(a, "printer_snapshot", &T_STATUS_INPUT, input, &in, err)) return false;
    Printer *p = pick_device(a, ctx->deps->devices, in.device_id, "there is no camera to read", err);
    if (!p) return false;
    Str jpeg;
    Err e = {};
    if (!printer_snapshot(p, a, &jpeg, &e)) {
        printer_unref(p);
        Str why = device_error_text(a, &e);
        return fail(a, err, TOOL_FAILED, "The camera gave no picture: %.*s", STR_ARG(why));
    }
    // The MCP layer sends this as an image, not as text.
    Json image = json_obj();
    json_set(a, &image, "mime_type", json_lit("image/jpeg"));
    json_set(a, &image, "data", json_from_str(base64_encode(a, jpeg)));
    *out = json_obj();
    json_set(a, out, "device_id", json_from_str(str_dup(a, p->info.id)));
    json_set(a, out, "name", json_from_str(str_dup(a, p->info.name)));
    json_set(a, out, "taken_at", json_from_i64(now_ms()));
    json_set(a, out, "size_bytes", json_from_u64(jpeg.len));
    json_set(a, out, "image", image);
    printer_unref(p);
    return true;
}

static bool list_filament_call(const ToolContext *ctx, Arena *a, const Json *input, Json *out, Err *err) {
    SpoolList spools = {};
    print_spools(ctx->deps->printing, a, &spools);
    Json list = json_arr();
    list_for(Spool, spool, &spools) json_push(a, &list, type_to_json(a, &T_SPOOL, spool));
    Json viewer = json_obj();
    json_set(a, &viewer, "kind", json_lit("filament"));
    *out = json_obj();
    json_set(a, out, "count", json_from_u64(spools.len));
    json_set(a, out, "spools", list);
    json_set(a, out, "viewer", viewer);
    return true;
}

static const Tool TOOLS[] = {
    {"list_devices", CAP_READ_DEVICES, LIST_DEVICES_DESCRIPTION, LIST_DEVICES_SCHEMA, READ_ONLY, nullptr,
     list_devices_call},
    {"printer_status", CAP_READ_DEVICES, PRINTER_STATUS_DESCRIPTION, PRINTER_STATUS_SCHEMA, READ_ONLY, nullptr,
     printer_status_call},
    {"printer_snapshot", CAP_CAMERA, PRINTER_SNAPSHOT_DESCRIPTION, PRINTER_SNAPSHOT_SCHEMA, READ_ONLY, nullptr,
     printer_snapshot_call},
    {"list_filament", CAP_READ_DEVICES, LIST_FILAMENT_DESCRIPTION, LIST_FILAMENT_SCHEMA, READ_ONLY, nullptr,
     list_filament_call},
};

void add_device_tools(ToolRegistry *r, const ToolDeps *d) {
    Err err = {};
    for (size_t i = 0; i < COUNT_OF(TOOLS); i++)
        if (!tools_add(r, &TOOLS[i], &err)) die("%.*s", STR_ARG(err.msg));
}
