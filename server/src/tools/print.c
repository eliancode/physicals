// Print tools: see the queue, and file a print request into it.
//
// Filing a request is the agent's usual end of the road: the request waits in the queue for a person to start it.
// Starting a print is a different tool (`start_print`, in manage.c), which needs its own capability.
#include "base/hash.h"
#include "tools/internal.h"

#define COMPONENT "physical_tools"
#define MAX_TITLE 120
#define MAX_NOTE 4000

#define QUEUE_STATUS_DESCRIPTION                                                                                       \
    "Show the shared print queue. Read-only. Returns `queue` (every print that waits, in the order they will "         \
    "print; `position` is per printer, 1 = next; `scheduled_for` marks a confirmed later start, `on_printer` "         \
    "that its file `printer_file` can be started on the printer's screen), `printing`, `printers` and `now` "          \
    "(this machine's time, for `not_before`). Only you see it: when the person asks to see the queue, call "           \
    "`show_card`. Pass a `request_id` (from `file_print_request`) to also get that one request's current `state` "     \
    "and what it means. States: queued, armed, running, done, failed, cancelled (older requests may also be "          \
    "declined or expired). Use it to check what happened to something you asked for, or to see how busy the "          \
    "printers are before filing another request. To act on a request, use `reorder_queue`, `remove_from_queue`, "      \
    "`start_print`, `unschedule_print` or `cancel_print`."
#define QUEUE_STATUS_SCHEMA                                                                                            \
    "{\"type\": \"object\", \"properties\": {\"request_id\": {\"type\": \"string\", \"description\": \"Optional: "     \
    "the `request_id` that `file_print_request` returned, to see that request's state.\"}}, "                          \
    "\"additionalProperties\": false}"
#define FILE_PRINT_REQUEST_DESCRIPTION                                                                                 \
    "Add a print to the shared print queue. It does NOT start the print. It shows the person one card with the "       \
    "3D layers, weight, time, the G-code checks and buttons to print it or remove it (cards show in Claude and "       \
    "Codex threads; in any other agent show the result's `picture` yourself). It works while another print runs: "     \
    "the new one goes to the end of the queue. The print starts only after a person has checked the bed is clear "     \
    "and the right filament is loaded. File once, when the design is ready: every call adds another card to the "      \
    "chat. If you have to change a filed print, `remove_from_queue` the old one first. Before calling this, "          \
    "slice the model with `slice_model` and use its result. Give: `device_id` (from `list_devices`), a short "         \
    "`title`, a clean `file_name` (the person reads it on the printer's screen), a `note` that tells the person "      \
    "what the print is for and anything they should know or check (for example 'test fit of the bracket, PETG "        \
    "spool must be loaded'), `material`, `preset_family`, and the sliced file as exactly one of `gcode_sha256` "       \
    "(from `slice_model`) or `gcode_path` (the absolute path of the .gcode file in your project). Optionally add "     \
    "`model_sha256` or `model_path` (absolute path) so the person gets a 3D preview of the model, `settings` "         \
    "(the key slicer settings you chose, as name to value, shown to the person), and `spool_id` (from "                \
    "`list_filament`) for the spool you expect. Set `time_lapse` only when the person asked for a video of this "      \
    "print. The server reads the G-code itself and refuses to file a request whose file fails its safety checks; "     \
    "the error says what to fix. File one request per distinct print; do not file duplicates. The result has the "     \
    "`request_id`, a `summary`, the `checks`, a `viewer` and a `picture` of the part (a PNG file). After filing, "     \
    "stop and tell the person it is in the queue and what to check. Call `start_print` only when the person asks "     \
    "you to print it."
#define FILE_PRINT_REQUEST_SCHEMA                                                                                      \
    "{\"type\": \"object\", \"required\": [\"device_id\", \"title\", \"file_name\", \"note\", \"material\", "          \
    "\"preset_family\"], \"properties\": {\"device_id\": {\"type\": \"string\", \"description\": \"The printer's "     \
    "id from `list_devices`.\"}, \"title\": {\"type\": \"string\", \"description\": \"Short name of the print, "       \
    "shown in the queue. At most 120 characters.\"}, \"file_name\": {\"type\": \"string\", \"maxLength\": 32, "        \
    "\"pattern\": \"^[a-z0-9]+(-[a-z0-9]+)*$\", \"description\": \"What the file is called on the printer's "          \
    "screen, such as `a8-front` or `phone-stand`: the part, in as few words as tell it apart. Lowercase words "        \
    "and digits joined by hyphens, no extension, at most 32 characters. Settings, reasons, sizes and 'reprint' "       \
    "belong in `title` or `note`. If the name is already in use the server adds -2, -3, and so on.\"}, \"note\": "     \
    "{\"type\": \"string\", \"description\": \"What the print is for and what the person should know or check. "       \
    "Plain sentences.\"}, \"material\": {\"type\": \"string\", \"description\": \"Filament material the G-code "       \
    "was sliced for, e.g. `PLA`.\"}, \"preset_family\": {\"type\": \"string\", \"description\": \"Slicer preset "      \
    "family used, e.g. `elegoo-cc2`.\"}, \"gcode_sha256\": {\"type\": \"string\", \"description\": \"SHA-256 of "      \
    "the sliced G-code, from the `slice_model` result. Give this OR `gcode_path`.\"}, \"gcode_path\": {\"type\": "     \
    "\"string\", \"description\": \"Absolute path to a .gcode file in your project, e.g. "                             \
    "`/home/me/Repos/bracket/bracket.gcode`. Give this OR `gcode_sha256`.\"}, \"model_sha256\": {\"type\": "           \
    "\"string\", \"description\": \"Optional: SHA-256 of the model, from `slice_model`, for the 3D preview.\"}, "      \
    "\"model_path\": {\"type\": \"string\", \"description\": \"Optional: absolute path to the STL or 3MF file in "     \
    "your project, for the 3D preview. Use instead of `model_sha256`.\"}, \"settings\": {\"type\": \"object\", "       \
    "\"description\": \"Optional: the key slicer settings you chose, as name to value (quality, supports, "            \
    "infill...). Shown to the person.\", \"additionalProperties\": {\"type\": [\"string\", \"number\", "               \
    "\"boolean\"]}}, \"spool_id\": {\"type\": \"string\", \"description\": \"Optional: id of the filament spool "      \
    "you expect, from `list_filament`.\"}, \"time_lapse\": {\"type\": \"boolean\", \"description\": \"Record a "       \
    "time-lapse with the printer's camera. Only when the person asked for one; never suggest it was recorded "         \
    "otherwise. Needs a printer with `can_record_time_lapse` in `list_devices`. After the print, "                     \
    "`export_time_lapse` saves the video. Default false.\"}}}"

static const char *state_hint(PrintState s) {
    switch (s) {
    case PRINT_DRAFTED: return "still being assembled";
    case PRINT_QUEUED: return "in the queue, waiting for a person to say the bed is clear";
    case PRINT_ARMED: return "a person started it; it is being sent to the printer";
    case PRINT_RUNNING: return "printing now";
    case PRINT_DONE: return "finished printing";
    case PRINT_FAILED: return "the print failed";
    case PRINT_DECLINED: return "a person declined it; see the reason and do not refile the same thing unchanged";
    case PRINT_CANCELLED: return "cancelled";
    case PRINT_EXPIRED: return "nobody answered in time";
    }
    return "";
}

typedef struct QueueInput {
    Str request_id; // optional
} QueueInput;
static const Field queue_fields[] = {FIELD(QueueInput, request_id, T_OPT_STR), FIELDS_END};
static const Type T_QUEUE_INPUT = TYPE_STRUCT(QueueInput, queue_fields);

static bool queue_status_call(const ToolContext *ctx, Arena *a, const Json *input, Json *out, Err *err) {
    QueueInput in = {};
    if (!tool_input(a, "queue_status", &T_QUEUE_INPUT, input, &in, err)) return false;
    Err e = {};
    if (!queue_snapshot(a, ctx->deps->printing, ctx->deps->devices, out, &e)) {
        Str why = print_error_text(a, &e);
        return fail(a, err, TOOL_FAILED, "Could not read the queue: %.*s", STR_ARG(why));
    }
    Json viewer = json_obj();
    json_set(a, &viewer, "kind", json_lit("queue"));
    json_set(a, out, "viewer", viewer);
    Str id = str_is_some(in.request_id) ? str_trim(in.request_id) : STR_NONE;
    if (id.len == 0) return true;
    PrintRequest r;
    if (!print_get(ctx->deps->printing, a, id, &r, &e)) {
        if (e.kind == PRINT_NOT_FOUND)
            return fail(a, err, TOOL_INVALID,
                        "There is no print request `%.*s`. Use the `request_id` that `file_print_request` returned.",
                        STR_ARG(id));
        Str why = print_error_text(a, &e);
        return fail(a, err, TOOL_FAILED, "Could not read the request: %.*s", STR_ARG(why));
    }
    Json v = request_view(a, &r);
    json_set(a, &v, "meaning", json_lit(state_hint(r.state)));
    json_set(a, out, "request", v);
    return true;
}

typedef struct FileInput {
    Str device_id, title, file_name, note, material, preset_family;
    Str gcode_sha256, gcode_path, model_sha256, model_path; // optional
    Json settings;
    Str spool_id; // optional
    bool time_lapse;
} FileInput;
static const Field file_fields[] = {
    FIELD(FileInput, device_id, T_STR),
    FIELD(FileInput, title, T_STR),
    FIELD(FileInput, file_name, T_STR),
    FIELD(FileInput, note, T_STR),
    FIELD(FileInput, material, T_STR),
    FIELD(FileInput, preset_family, T_STR),
    FIELD(FileInput, gcode_sha256, T_OPT_STR),
    FIELD(FileInput, gcode_path, T_OPT_STR),
    FIELD(FileInput, model_sha256, T_OPT_STR),
    FIELD(FileInput, model_path, T_OPT_STR),
    FIELD_F(FileInput, settings, T_JSON, F_DEFAULT),
    FIELD(FileInput, spool_id, T_OPT_STR),
    FIELD_F(FileInput, time_lapse, T_BOOL, F_DEFAULT),
    FIELDS_END,
};
static const Type T_FILE_INPUT = TYPE_STRUCT(FileInput, file_fields);

static bool blob_from_sha(const ToolContext *ctx, Arena *a, Str given, Str name, Str media_type, BlobRef *out,
                          Err *err) {
    Str sha = str_lower(a, str_trim(given));
    if (!is_sha256(sha))
        return fail(a, err, TOOL_INVALID,
                    "`%.*s` is not a SHA-256 (64 hex characters). Use the `gcode.sha256` from `slice_model`.",
                    STR_ARG(sha));
    Str data;
    Err e = {};
    if (!blob_get(a, ctx->deps->blobs, sha, &data, &e))
        return fail(a, err, TOOL_INVALID,
                    "No stored file has the SHA-256 `%.*s`. Use the value `slice_model` returned, or give "
                    "`gcode_path` instead.",
                    STR_ARG(sha));
    *out = (BlobRef){.sha256 = sha, .size = data.len, .name = name, .media_type = media_type};
    return true;
}

static bool blob_from_path(const ToolContext *ctx, Arena *a, Str path, Str media_type, BlobRef *out, Err *err) {
    Str resolved, data;
    if (!resolve_existing(a, &ctx->roots, path, &resolved, err)) return false;
    if (!read_workspace_file(a, resolved, &data, err)) return false;
    Str name = path_name(resolved);
    if (!str_is_some(name) || !utf8_valid(name)) name = S("file");
    Err e = {};
    if (!blob_put(a, ctx->deps->blobs, data, name, media_type, out, &e))
        return fail(a, err, TOOL_FAILED, "Could not store the file: %.*s", STR_ARG(e.msg));
    return true;
}

// The biggest picture inside the G-code, as a PNG. STR_NONE when there is none.
static Str embedded_picture(Arena *a, Str gcode) {
    // The pictures are near the start; a long print is tens of megabytes.
    Str head = utf8_lossy(a, str_sub(gcode, 0, 1024 * 1024));
    Str best = STR_NONE;
    const Str begin = S("; thumbnail begin ");
    ptrdiff_t at = str_find(head, begin);
    while (at >= 0) {
        Str block = str_from_pos(head, (size_t)at + begin.len);
        at = str_find(block, begin);
        if (at >= 0) {
            head = block;
            block = str_sub(block, 0, (size_t)at);
        }
        ptrdiff_t end = str_find(block, S("; thumbnail end"));
        if (end < 0) continue;
        Str body = str_sub(block, 0, (size_t)end), line, png;
        Buf data = {};
        for (bool first = true; str_next_line(&body, &line); first = false) {
            if (first) continue; // the size of the picture
            while (str_starts(line, S(";"))) line = str_from_pos(line, 1);
            buf_str(&data, str_trim(line));
        }
        if (base64_decode(a, buf_view(&data), &png) && str_starts(png, S("\x89PNG")) && png.len >= best.len) best = png;
        buf_free(&data);
    }
    return best;
}

// Writes the G-code's picture where an agent can embed it from. STR_NONE when there is none; the print is filed either
// way, so a failed write is only logged.
static Str save_picture(Arena *a, Str dir, Str sha256, Str gcode) {
    Str png = embedded_picture(a, gcode);
    if (!str_is_some(png)) return STR_NONE;
    Str file = path_join(a, dir, str_fmt(a, "%.*s.png", STR_ARG(sha256)));
    Err e = {};
    if (make_dirs(a, dir, 0777, &e) && file_write(a, file, png, 0666, &e)) return file;
    log_warn("could not write the picture %.*s: %.*s", STR_ARG(file), STR_ARG(e.msg));
    return STR_NONE;
}

static bool file_call(const ToolContext *ctx, Arena *a, const Json *input, Json *out, Err *err) {
    FileInput in = {};
    if (!tool_input(a, "file_print_request", &T_FILE_INPUT, input, &in, err)) return false;
    Str title = str_trim(in.title), note = str_trim(in.note);
    if (title.len == 0 || utf8_count(title) > MAX_TITLE)
        return fail(a, err, TOOL_INVALID, "`title` must be 1 to %d characters.", MAX_TITLE);
    if (note.len == 0 || utf8_count(note) > MAX_NOTE)
        return fail(a, err, TOOL_INVALID, "`note` must say what the print is for (1 to %d characters).", MAX_NOTE);
    Str file_name = str_trim(in.file_name), problem;
    if (!check_file_name(a, file_name, &problem))
        return fail(a, err, TOOL_INVALID,
                    "`file_name` \"%.*s\" is not a clean name for the printer's screen: %.*s. Name the part, "
                    "such as `a8-front` or `phone-stand`.",
                    STR_ARG(file_name), STR_ARG(problem));
    Str device_id = str_trim(in.device_id);
    Printer *p = devices_get(ctx->deps->devices, device_id);
    if (!p) {
        PrinterRefs printers = {};
        devices_list(ctx->deps->devices, a, &printers);
        StrList known = {};
        for (size_t i = 0; i < printers.len; i++) list_push(a, &known, str_dup(a, printers.items[i]->info.id));
        printer_refs_free(&printers);
        Str ids = known.len == 0 ? S("none") : str_join(a, known.items, known.len, S(", "));
        return fail(a, err, TOOL_INVALID,
                    "There is no printer with id `%.*s`. Known printers: %.*s. Call `list_devices`.",
                    STR_ARG(device_id), STR_ARG(ids));
    }
    // Everything needed of the printer is taken now, so no path below has to release it.
    PrinterProfile profile;
    printer_profile(p, a, &profile);
    Str printer_name = str_dup(a, p->info.name);
    printer_unref(p);
    if (in.time_lapse && !permissions_allow(ctx->permissions, CAP_CAMERA))
        return fail(a, err, TOOL_DENIED,
                    "`time_lapse` records with the printer's camera, which needs the `camera` capability. The person "
                    "can add it to `extra` in the server's config. Nothing was filed; leave `time_lapse` out to file "
                    "the print without a video.");

    BlobRef gcode, model;
    Str name = str_fmt(a, "%.*s.gcode", STR_ARG(file_name));
    if (str_is_some(in.gcode_sha256) == str_is_some(in.gcode_path))
        return fail(a, err, TOOL_INVALID, "Give the sliced file as exactly one of `gcode_sha256` or `gcode_path`.");
    if (str_is_some(in.gcode_sha256) ? !blob_from_sha(ctx, a, in.gcode_sha256, name, S("text/x.gcode"), &gcode, err)
                                     : !blob_from_path(ctx, a, in.gcode_path, S("text/x.gcode"), &gcode, err))
        return false;
    bool has_model = true;
    if (str_is_some(in.model_sha256) && str_is_some(in.model_path))
        return fail(a, err, TOOL_INVALID, "Give the model as at most one of `model_sha256` or `model_path`.");
    if (str_is_some(in.model_sha256)) {
        Str stl = str_fmt(a, "%.*s.stl", STR_ARG(file_name));
        if (!blob_from_sha(ctx, a, in.model_sha256, stl, S("model/stl"), &model, err)) return false;
    } else if (str_is_some(in.model_path)) {
        Str media = str_ends(str_lower(a, in.model_path), S(".3mf")) ? S("model/3mf") : S("model/stl");
        if (!blob_from_path(ctx, a, in.model_path, media, &model, err)) return false;
    } else {
        has_model = false;
    }
    StrMap settings = {};
    if (in.settings.type != J_NULL && !stringify_map(a, "settings", &in.settings, &settings, err)) return false;

    Str spool_id = str_is_some(in.spool_id) ? str_trim(in.spool_id) : STR_NONE;
    NewPrintRequest n = {
        .device_id = device_id,
        .title = title,
        .file_name = file_name,
        .note = note,
        .model = has_model ? &model : nullptr,
        .gcode = gcode,
        .material = str_trim(in.material),
        .preset_family = str_trim(in.preset_family),
        .settings = settings,
        .spool_id = spool_id.len ? spool_id : STR_NONE,
        .time_lapse = in.time_lapse,
    };
    PrintRequest req;
    Err e = {};
    if (!print_file_request(ctx->deps->printing, a, &n, &req, &e)) {
        if (e.kind == PRINT_REFUSED)
            return fail(a, err, TOOL_FAILED,
                        "The request was refused and NOT filed: %.*s. Fix the problem (re-slice or change the "
                        "settings if the G-code is at fault) and file again.",
                        STR_ARG(e.msg));
        if (e.kind == PRINT_NOT_FOUND) return fail(a, err, TOOL_INVALID, "Not found: %.*s.", STR_ARG(e.msg));
        return fail(a, err, TOOL_FAILED, "Could not file the request: %.*s", STR_ARG(e.msg));
    }

    // The G-code checks the person sees. The server's own analysis, run again on the stored file so the result shows
    // the checks in full (the request keeps only its summary).
    Str data;
    if (!blob_get(a, ctx->deps->blobs, req.gcode.sha256, &data, &e))
        return fail(a, err, TOOL_FAILED, "Could not read the filed G-code back: %.*s", STR_ARG(e.msg));
    Str picture = save_picture(a, ctx->deps->pictures_dir, req.gcode.sha256, data);
    GcodeReport report = {};
    gcode_analyze(a, utf8_lossy(a, data), &profile, req.summary.material, &report);
    Json checks = json_arr();
    list_for(GcodeCheck, c, &report.checks) {
        Json check = json_obj();
        json_set(a, &check, "name", json_from_str(c->name));
        json_set(a, &check, "ok", json_from_bool(c->ok));
        json_set(a, &check, "detail", json_from_str(c->detail));
        json_push(a, &checks, check);
    }
    OptU32 place = {};
    Err ignored = {};
    if (!place_of(a, ctx->deps->printing, req.id, &place, &ignored)) place.has = false;
    Json state = type_to_json(a, &T_PRINT_STATE, &req.state);
    Json settings_json = json_obj();
    list_for(StrPair, s, &req.summary.settings) json_set_str(a, &settings_json, s->key, json_from_str(s->value));

    Json summary = json_obj();
    json_set(a, &summary, "weight_g", json_from_f64(round2(req.summary.weight_g)));
    json_set(a, &summary, "print_time", json_from_str(print_time_text(a, req.summary.time_s)));
    json_set(a, &summary, "material", json_from_str(req.summary.material));
    json_set(a, &summary, "preset", json_from_str(req.summary.preset_family));
    json_set(a, &summary, "layer_height_mm", json_from_f64(round2(report.layer_height_mm)));
    json_set(a, &summary, "printer", json_from_str(printer_name));
    json_set(a, &summary, "request_id", json_from_str(req.id));
    json_set(a, &summary, "state", state);

    *out = json_obj();
    json_set(a, out, "ok", json_from_bool(true));
    json_set(a, out, "request_id", json_from_str(req.id));
    json_set(a, out, "state", state);
    json_set(a, out, "position", place.has ? json_from_u64(place.v) : json_null());
    json_set(a, out, "title", json_from_str(req.title));
    json_set(a, out, "printer_file", json_from_str(printer_file(a, &req)));
    json_set(a, out, "device_id", json_from_str(req.device_id));
    json_set(a, out, "gcode", blob_view(a, &req.gcode));
    json_set(a, out, "summary", summary);
    json_set(a, out, "settings", settings_json);
    json_set(a, out, "time_lapse", json_from_bool(req.time_lapse));
    json_set(a, out, "checks", checks);
    json_set(a, out, "viewer", viewer_ref(a, "gcode", req.gcode.sha256));
    json_set(a, out, "picture", json_from_str(picture));
    json_set(a, out, "message",
             json_lit("The print is in the queue. Nothing has been printed. It starts once a person says the bed "
                      "is clear: to you, with the button on its card or in the desktop notification, or by "
                      "starting `printer_file` on the printer's screen. Say briefly what to check and stop "
                      "there. Call `start_print` only if the person asks you to print it. Use "
                      "`queue_status` with this `request_id` later to see what happened to it. The card shows only in "
                      "Claude and Codex threads. If you are another agent (Devin, or any agent T3 Code runs over ACP), "
                      "the person sees NO card and no layer view: embed `picture` as a Markdown image, give the time "
                      "and weight, and do not point at a preview or at buttons."));
    return true;
}

static const Tool TOOLS[] = {
    {"queue_status", CAP_READ_DEVICES, QUEUE_STATUS_DESCRIPTION, QUEUE_STATUS_SCHEMA, READ_ONLY, nullptr,
     queue_status_call},
    {"file_print_request", CAP_REQUEST_PRINT, FILE_PRINT_REQUEST_DESCRIPTION, FILE_PRINT_REQUEST_SCHEMA, nullptr,
     VIEWER_META, file_call},
};

void add_print_tools(ToolRegistry *r, const ToolDeps *d) {
    Err err = {};
    for (size_t i = 0; i < COUNT_OF(TOOLS); i++)
        if (!tools_add(r, &TOOLS[i], &err)) die("%.*s", STR_ARG(err.msg));
}
