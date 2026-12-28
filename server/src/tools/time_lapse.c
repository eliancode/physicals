// `export_time_lapse`: save the video of one print, which the person asked for when it was filed.
#include "tools/internal.h"
#include <sys/stat.h>

#define EXPORT_TIME_LAPSE_DESCRIPTION                                                                                  \
    "Save the time-lapse video of one finished print into a folder of the project. Works only for a print filed "      \
    "with `time_lapse: true` that has ended, and gives only that print's video. Call it when the person wants "        \
    "the video. The printer makes the video only when asked, and only while it is idle: the first call may "           \
    "answer `rendering`. Then tell the person it takes a few minutes and end your turn; do not call it in a "          \
    "loop. The video shows the person's printer and room: keep it out of git, pull requests and uploads unless "       \
    "they ask for that."
#define EXPORT_TIME_LAPSE_SCHEMA                                                                                       \
    "{\"type\": \"object\", \"required\": [\"request_id\", \"folder\"], \"properties\": {\"request_id\": "             \
    "{\"type\": \"string\", \"description\": \"The print's `request_id`, from `file_print_request`.\"}, "              \
    "\"folder\": {\"type\": \"string\", \"description\": \"Absolute path of an existing folder in your project "       \
    "to save the video in.\"}}, \"additionalProperties\": false}"

typedef struct ExportInput {
    Str request_id, folder;
} ExportInput;
static const Field export_fields[] = {FIELD(ExportInput, request_id, T_STR), FIELD(ExportInput, folder, T_STR),
                                      FIELDS_END};
static const Type T_EXPORT_INPUT = TYPE_STRUCT(ExportInput, export_fields);

static void answer(Arena *a, Json *out, Str id, const char *status) {
    *out = json_obj();
    json_set(a, out, "request_id", json_from_str(id));
    json_set(a, out, "status", json_lit(status));
}

static bool export_call(const ToolContext *ctx, Arena *a, const Json *input, Json *out, Err *err) {
    ExportInput in = {};
    if (!tool_input(a, "export_time_lapse", &T_EXPORT_INPUT, input, &in, err)) return false;
    Str id = str_trim(in.request_id);
    PrintRequest request;
    if (!request_or_explain(a, ctx->deps->printing, id, &request, err)) return false;
    if (!request.time_lapse)
        return fail(a, err, TOOL_INVALID,
                    "`%.*s` was not filed with `time_lapse`, so no video of it was asked for. Nothing was read from "
                    "the printer.",
                    STR_ARG(id));
    if (request.state != PRINT_DONE && request.state != PRINT_FAILED && request.state != PRINT_CANCELLED)
        return fail(a, err, TOOL_INVALID,
                    "`%.*s` has not ended yet. Export the video after the print; the server messages you then.",
                    STR_ARG(id));
    Str folder;
    if (!resolve_folder(a, &ctx->roots, in.folder, &folder, err)) return false;
    Str file = printer_file(a, &request);
    Str stem = file;
    while (str_ends(stem, S(".gcode"))) stem.len -= sizeof(".gcode") - 1;
    Str target = path_join(a, folder, str_fmt(a, "%.*s-time-lapse.mp4", STR_ARG(stem)));
    struct stat st;
    if (lstat(str_c(a, target), &st) == 0)
        return fail(a, err, TOOL_INVALID, "`%.*s` is already there and was not replaced.", STR_ARG(target));
    if (!ensure_writable(a, folder, err)) return false;
    Printer *p = devices_get(ctx->deps->devices, request.device_id);
    if (!p)
        return fail(a, err, TOOL_FAILED, "The printer `%.*s` of this print is no longer configured.",
                    STR_ARG(request.device_id));
    TimeLapseState state;
    Str video = STR_NONE;
    Err e = {};
    bool got = printer_time_lapse(p, a, file, &state, &video, &e);
    printer_unref(p);
    if (!got) {
        Str why = device_error_text(a, &e);
        return fail(a, err, TOOL_FAILED, "Could not get the time-lapse: %.*s", STR_ARG(why));
    }
    switch (state) {
    case TIME_LAPSE_NOT_RECORDED:
        answer(a, out, id, "not_recorded");
        json_set(a, out, "message",
                 json_lit("The printer has no recording of this print. Tell the person; a new print is the only way "
                          "to get one."));
        break;
    case TIME_LAPSE_RENDERING:
        answer(a, out, id, "rendering");
        json_set(a, out, "message",
                 json_lit("The printer is making the video, which takes a few minutes. Tell the person and end your "
                          "turn. Call this again when they ask; do not poll."));
        break;
    case TIME_LAPSE_READY:
        if (!write_file_no_follow(a, target, video, err)) return false;
        answer(a, out, id, "saved");
        json_set(a, out, "path", json_from_str(target));
        json_set(a, out, "size_bytes", json_from_u64(video.len));
        json_set(a, out, "message",
                 json_lit("Saved. It shows the person's printer and room: keep it out of git and uploads unless "
                          "they ask."));
        break;
    }
    return true;
}

static const Tool EXPORT_TIME_LAPSE = {
    "export_time_lapse", CAP_CAMERA, EXPORT_TIME_LAPSE_DESCRIPTION, EXPORT_TIME_LAPSE_SCHEMA, nullptr, nullptr,
    export_call};

void add_time_lapse_tools(ToolRegistry *r, const ToolDeps *d) {
    Err err = {};
    if (!tools_add(r, &EXPORT_TIME_LAPSE, &err)) die("%.*s", STR_ARG(err.msg));
}
