// CAD tools: build a part from the agent's project, measure a finished part and look at it.
//
// All three run the CAD program (`deps->cad_program`) as a child in its own process group with a hard time limit. It
// prints one JSON line. A build writes the `.step` and `.stl` next to the source (a design of several parts: one `.stl`
// per part). The STL and the design card's data are kept in the blob store, so the viewer and the print request can
// refer to them by hash.
#include "tools/internal.h"

#include <math.h>
#include <signal.h>

// What tells an agent how parts are written. The functions themselves are in `cad_guide`. CAD_SOURCE_HELP goes into a
// JSON string, so it must need no escaping.
#define CAD_SOURCE_EXT "c"
#define CAD_BUILD_DESCRIPTION                                                                                          \
    "Build a 3D part, or a design of several parts, from a C file in your project. Use it after every change to the "  \
    "source. The file includes `cad.h` and has a function `Shape part(void)` that returns the finished shape; "        \
    "`cad_guide` lists the functions, so read it before you write your first part. Dimensions are in millimetres. On " \
    "success the `.step` and `.stl` are written next to the source (named after the file, or `name` if given). Check " \
    "the result against what you meant: `warnings`; `holes` and `cylinders` with their size, depth and position as "   \
    "built; and after an edit `change`, which says where material was added or removed since the last build and "      \
    "which holes went or came (`same_shape` means your edit did nothing). `output` is what the source printed, so "    \
    "`printf` the values you want to know, and `check` the dimensions the person gave you. Pass `views` to get a "     \
    "picture as well. The result also has the bounding box, volume, solid count, `valid` and `watertight` flags and "  \
    "an upper bound of the PLA mass. On failure the error names the line of your file: fix it and build again. A "     \
    "build is stopped after 180 seconds.\n\n"                                                                          \
    "SEVERAL PARTS: return a `group` of labelled, placed parts. You get `parts` (each with its own numbers and "       \
    "`stl`), `plate` (one `.stl` with every printed part side by side, so they are one print) and `clashes`: parts "   \
    "that overlap, at rest or during a `motion`. `design_sha256` is for `show_card`."
#define CAD_SOURCE_HELP                                                                                                \
    "Absolute path to the .c file of the part in your project, e.g. `/home/me/Repos/bracket/cad/bracket/bracket.c`."
#define CAD_NOT_A_SOURCE                                                                                               \
    "`%.*s` is not a .c file. Parts are written in C with `cad.h`: `cad_guide` shows how. (A build123d .py file has "  \
    "to be written again; its .step still works in the other tools.)"
#define CAD_START_HINT                                                                                                 \
    "`physical-cad` is built and installed with the server; `physical-server doctor` says what is missing."

#define WORKER_TIMEOUT_MS 180000
// How much of the worker's stderr is kept for an error message.
#define STDERR_TAIL_BYTES 4096
#define MAX_REPORT_BYTES (64 * 1024 * 1024)
// Most pictures one call draws, and most files it reads besides the part. The worker checks the views themselves.
#define MAX_VIEWS 4
#define MAX_OTHER_FILES 8

typedef struct CadInput {
    Str source, name;
    StrList views;
} CadInput;
static const Field cad_fields[] = {FIELD(CadInput, source, T_STR), FIELD(CadInput, name, T_OPT_STR),
                                   FIELD_F(CadInput, views, T_STR_LIST, F_DEFAULT), FIELDS_END};
static const Type cad_input = {.kind = K_STRUCT, .name = "CadInput", .size = sizeof(CadInput), .fields = cad_fields};

typedef struct InspectInput {
    Str file;
    StrList against;
    Str compare_to;
} InspectInput;
static const Field inspect_fields[] = {FIELD(InspectInput, file, T_STR),
                                       FIELD_F(InspectInput, against, T_STR_LIST, F_DEFAULT),
                                       FIELD(InspectInput, compare_to, T_OPT_STR), FIELDS_END};
static const Type inspect_input = {
    .kind = K_STRUCT, .name = "InspectInput", .size = sizeof(InspectInput), .fields = inspect_fields};

typedef struct Zoom {
    double at[3];
    double size;
} Zoom;
static const Type point = TYPE_FIXED(T_F64, 3, sizeof(double));
static const Field zoom_fields[] = {FIELD(Zoom, at, point), FIELD(Zoom, size, T_F64), FIELDS_END};
static const Type zoom_type = {.kind = K_STRUCT, .name = "Zoom", .size = sizeof(Zoom), .fields = zoom_fields};
static const Type opt_zoom = TYPE_PTR(zoom_type);

typedef struct LookInput {
    Str file;
    StrList views, with;
    const Zoom *zoom;
} LookInput;
static const Field look_fields[] = {FIELD(LookInput, file, T_STR), FIELD(LookInput, views, T_STR_LIST),
                                    FIELD_F(LookInput, with, T_STR_LIST, F_DEFAULT), FIELD(LookInput, zoom, opt_zoom),
                                    FIELDS_END};
static const Type look_input = {
    .kind = K_STRUCT, .name = "LookInput", .size = sizeof(LookInput), .fields = look_fields};

static void arg(Arena *a, StrList *args, Str value) { list_push(a, args, value); }

static Str exit_status(Arena *a, const ProcResult *r) {
    if (!r->signal) return str_fmt(a, "exit status: %d", r->exit_code);
    const char *name = sigabbrev_np(r->signal);
    if (!name) return str_fmt(a, "signal: %d", r->signal);
    return str_fmt(a, "signal: %d (SIG%s)", r->signal, name);
}

// The worker's JSON line: the last non-empty line of its stdout.
static bool last_json_line(Arena *a, Str out, Json *report) {
    Str rest = utf8_lossy(a, out), line, last = STR_NONE;
    while (str_next_line(&rest, &line))
        if (str_trim(line).len) last = line;
    return str_is_some(last) && json_parse(a, str_trim(last), report, &(Err){}) && report->type == J_OBJ;
}

// Runs the worker and gives its report, which says itself whether it is `ok`.
static bool run_worker(const ToolContext *ctx, Arena *a, StrList args, Json *report, Err *err) {
    const ToolDeps *d = ctx->deps;
    int64_t timeout_ms = d->cad_timeout_ms ? d->cad_timeout_ms : WORKER_TIMEOUT_MS;
    StrList argv = {};
    arg(a, &argv, d->cad_program);
    list_for(Str, it, &args) arg(a, &argv, *it);
    arg(a, &argv, S("--timeout-s"));
    arg(a, &argv, str_fmt(a, "%lld", (long long)MAX(timeout_ms / 1000, 1)));

    ProcSpec spec = {.argv = argv, .in = FD_NULL, .out = FD_PIPE, .err = FD_PIPE, .own_group = true};
    ProcLimits limits = {.timeout_ms = timeout_ms,
                         .max_out = MAX_REPORT_BYTES,
                         .max_err = STDERR_TAIL_BYTES,
                         .keep_tail = true,
                         .cancel = ctx->cancel};
    ProcResult res;
    Err e = {};
    if (!proc_run(a, spec, limits, &res, &e)) {
        Str why = os_error(a, e.kind);
        return fail(a, err, TOOL_FAILED, "Could not start the CAD worker (%.*s): %.*s. " CAD_START_HINT,
                    STR_ARG(d->cad_program), STR_ARG(why));
    }
    if (res.timed_out)
        return fail(a, err, TOOL_FAILED,
                    "The CAD worker ran longer than %lld s and was killed. Look for something very slow (a large "
                    "fillet or boolean on many faces, a huge loop) and simplify it.",
                    (long long)(timeout_ms / 1000));
    if (res.cancelled) return fail(a, err, TOOL_FAILED, "The CAD worker failed while running: the server is stopping");
    if (!last_json_line(a, res.out, report)) {
        Str status = exit_status(a, &res);
        Str tail = str_trim(utf8_lossy(a, res.err));
        return fail(a, err, TOOL_FAILED,
                    "The CAD worker did not report a result (exit status %.*s). Its stderr ends with:\n%.*s",
                    STR_ARG(status), STR_ARG(tail));
    }
    if (res.signal || res.exit_code != 0) json_set(a, report, "ok", json_from_bool(false));
    return true;
}

static bool report_ok(const Json *report) { return json_bool(json_get(report, "ok"), false); }

static Str report_text(const Json *report, const char *key) {
    Str s = json_str(json_get(report, key));
    return str_is_some(s) ? str_trim(s) : S("");
}

// What went wrong, from a report that is not `ok`: the error, the end of the traceback and what the script printed.
static Str failure_reason(Arena *a, const Json *report) {
    Str error = report_text(report, "error");
    Buf msg = {};
    if (error.len)
        buf_fmt(&msg, "%.*s.", STR_ARG(error));
    else
        buf_str(&msg, S("unknown error."));
    static const struct {
        const char *title, *key;
    } parts[] = {{"Traceback (end)", "traceback_tail"}, {"The script printed", "output"}};
    for (size_t i = 0; i < COUNT_OF(parts); i++) {
        Str text = report_text(report, parts[i].key);
        if (text.len) buf_fmt(&msg, "\n%s:\n%.*s", parts[i].title, STR_ARG(text));
    }
    return buf_take(&msg, a);
}

// A command that only reads finished parts.
static bool read_parts(const ToolContext *ctx, Arena *a, StrList args, Json *out, Err *err) {
    if (!run_worker(ctx, a, args, out, err)) return false;
    if (report_ok(out)) return true;
    Str why = failure_reason(a, out);
    return fail(a, err, TOOL_FAILED, "%.*s", STR_ARG(why));
}

static bool views_arg(Arena *a, const StrList *views, Str *out, Err *err) {
    if (views->len == 0 || views->len > MAX_VIEWS)
        return fail(a, err, TOOL_INVALID, "Give 1 to %d `views`, not %zu.", MAX_VIEWS, views->len);
    Json list = json_arr();
    list_for(Str, it, views) json_push(a, &list, json_from_str(*it));
    *out = json_text(a, &list);
    return true;
}

// A finished part the agent names: a STEP file in its project.
static bool step_file(const ToolContext *ctx, Arena *a, Str requested, Str *path, Err *err) {
    if (!resolve_existing(a, &ctx->roots, requested, path, err)) return false;
    Str ext = path_ext(*path);
    if (str_is_some(ext) && (str_eq_nocase(ext, S("step")) || str_eq_nocase(ext, S("stp")))) return true;
    return fail(a, err, TOOL_INVALID,
                "`%.*s` is not a STEP file. `cad_build` writes a `.step` next to the part's source; pass that one.",
                STR_ARG(requested));
}

// `flag file` for each file, for a list the agent gives.
static bool step_files(const ToolContext *ctx, Arena *a, Str flag, const StrList *requested, StrList *args, Err *err) {
    if (requested->len > MAX_OTHER_FILES)
        return fail(a, err, TOOL_INVALID, "At most %d other files at once, not %zu.", MAX_OTHER_FILES, requested->len);
    list_for(Str, it, requested) {
        Str path;
        if (!step_file(ctx, a, *it, &path, err)) return false;
        arg(a, args, flag);
        arg(a, args, path);
    }
    return true;
}

// ---- cad_build ------------------------------------------------------------------------------------------------------

// `40`, `2.5`, `2.97`: at most two decimals, no trailing zeros.
static Str num(Arena *a, double x) {
    Str s = str_fmt(a, "%.2f", x);
    while (s.len && s.ptr[s.len - 1] == '0') s.len--;
    while (s.len && s.ptr[s.len - 1] == '.') s.len--;
    return s;
}

static double number(const Json *v) {
    double x = 0;
    json_f64(v, &x);
    return x;
}

static int64_t count_of(const Json *v) { return json_is(v, J_ARR) ? (int64_t)v->arr.len : 0; }

// The flat summary the viewer shows: label to string or number. A design of several parts has no mesh of its own.
static Json summary(Arena *a, const Json *v) {
    double size[3] = {};
    size_t n = 0;
    const Json *values = json_path(v, "bbox.size");
    for (size_t i = 0; json_is(values, J_ARR) && i < values->arr.len; i++) {
        double x;
        if (!json_f64(&values->arr.items[i], &x)) continue;
        if (n < 3) size[n] = x;
        n++;
    }
    Str dims = S("unknown");
    if (n == 3) {
        Str x = num(a, size[0]), y = num(a, size[1]), z = num(a, size[2]);
        dims = str_fmt(a, "%.*s x %.*s x %.*s mm", STR_ARG(x), STR_ARG(y), STR_ARG(z));
    }
    Str volume = num(a, number(json_get(v, "volume_mm3")) / 1000.0);
    Str mass = num(a, number(json_get(v, "solid_mass_pla_g")));
    Json out = json_obj();
    json_set(a, &out, "size", json_from_str(dims));
    json_set(a, &out, "volume", json_from_str(str_fmt(a, "%.*s cm3", STR_ARG(volume))));
    json_set(a, &out, "solid_mass_pla", json_from_str(str_fmt(a, "%.*s g (upper bound)", STR_ARG(mass))));
    json_set(a, &out, "warnings", json_from_i64(count_of(json_get(v, "warnings"))));
    if (json_is(json_get(v, "parts"), J_ARR)) {
        json_set(a, &out, "parts", json_from_i64(count_of(json_get(v, "parts"))));
        json_set(a, &out, "clashes", json_from_i64(count_of(json_get(v, "clashes"))));
    } else {
        const Json *triangles = json_get(v, "triangles"), *solids = json_get(v, "solids");
        json_set(a, &out, "triangles", triangles ? *triangles : json_null());
        json_set(a, &out, "solids", solids ? *solids : json_null());
        static const char *const flags[] = {"watertight", "valid"};
        for (size_t i = 0; i < COUNT_OF(flags); i++)
            json_set(a, &out, flags[i], json_lit(json_bool(json_get(v, flags[i]), false) ? "yes" : "no"));
    }
    return out;
}

static bool keep(const ToolContext *ctx, Arena *a, Str data, Str name, Str media, Str *sha, Err *err) {
    BlobRef blob;
    Err e = {};
    if (!blob_put(a, ctx->deps->blobs, data, name, media, &blob, &e))
        return fail(a, err, TOOL_FAILED, "Could not store the result: %.*s", STR_ARG(e.msg));
    *sha = blob.sha256;
    return true;
}

static bool usable_name(Str name) {
    if (name.len == 0 || name.len > 64) return false;
    for (size_t i = 0; i < name.len; i++) {
        char c = name.ptr[i];
        bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
        if (!ok) return false;
    }
    return true;
}

// The result of a build that worked, with the STL and the card's data kept in the blob store.
static bool build_result(const ToolContext *ctx, Arena *a, Str design, const Json *report, Json *out, Err *err) {
    Str stem = json_str(json_get(report, "name"));
    if (!str_is_some(stem)) stem = S("part");
    *out = *report;
    json_set(a, out, "summary", summary(a, report));
    Str stl = json_str(json_get(report, "stl"));
    if (str_is_some(stl)) {
        Str data = {}, sha = {};
        Err e = {};
        if (!file_read(a, stl, SIZE_MAX, &data, &e)) {
            Str why = os_error(a, e.kind);
            return fail(a, err, TOOL_FAILED, "The CAD worker wrote no readable STL: %.*s", STR_ARG(why));
        }
        if (!keep(ctx, a, data, str_fmt(a, "%.*s.stl", STR_ARG(stem)), S("model/stl"), &sha, err)) return false;
        json_set(a, out, "viewer", viewer_ref(a, "model", sha));
        json_set(a, out, "stl_sha256", json_from_str(sha));
    } else if (!json_is(json_get(report, "parts"), J_ARR)) {
        return fail(a, err, TOOL_FAILED, "The CAD worker reported success without an STL file.");
    }
    // Missing when it could not be drawn; the report's `note` says why, and the part itself is fine.
    Str data = {}, sha = {};
    if (file_read(a, design, SIZE_MAX, &data, &(Err){})) {
        Str name = str_fmt(a, "%.*s.design.json", STR_ARG(stem));
        if (!keep(ctx, a, data, name, S("application/json"), &sha, err)) return false;
        json_set(a, out, "design_sha256", json_from_str(sha));
    }
    return true;
}

static bool cad_build(const ToolContext *ctx, Arena *a, const Json *input, Json *out, Err *err) {
    CadInput in = {};
    if (!tool_input(a, "cad_build", &cad_input, input, &in, err)) return false;
    if (str_is_some(in.name) && !usable_name(in.name))
        return fail(a, err, TOOL_INVALID,
                    "`name` `%.*s` is not usable. Use 1 to 64 letters, digits, `_` or `-`, or leave it out.",
                    STR_ARG(in.name));
    Str source;
    if (!resolve_existing(a, &ctx->roots, in.source, &source, err)) return false;
    Str ext = path_ext(source);
    if (!str_is_some(ext) || !str_eq(ext, S(CAD_SOURCE_EXT)))
        return fail(a, err, TOOL_INVALID, CAD_NOT_A_SOURCE, STR_ARG(in.source));
    Str out_dir = path_dir(source);
    if (!str_is_some(out_dir)) return fail(a, err, TOOL_FAILED, "The source file has no folder.");
    if (!ensure_writable(a, out_dir, err)) return false;

    StrList args = {};
    arg(a, &args, S("build"));
    arg(a, &args, S("--source"));
    arg(a, &args, source);
    arg(a, &args, S("--out-dir"));
    arg(a, &args, out_dir);
    if (str_is_some(in.name)) {
        arg(a, &args, S("--name"));
        arg(a, &args, in.name);
    }
    if (in.views.len) {
        Str views;
        if (!views_arg(a, &in.views, &views, err)) return false;
        arg(a, &args, S("--views"));
        arg(a, &args, views);
    }
    // The card's data is for the server, not a file for the project.
    Str aside = temp_dir(a, "physical-cad-");
    Str design = path_join(a, aside, S("design.json"));
    arg(a, &args, S("--design"));
    arg(a, &args, design);

    Json report;
    bool ok = run_worker(ctx, a, args, &report, err);
    if (ok && !report_ok(&report)) {
        Str why = failure_reason(a, &report);
        ok = fail(a, err, TOOL_FAILED, "The part did not build: %.*s\nFix the source and call `cad_build` again.",
                  STR_ARG(why));
    }
    ok = ok && build_result(ctx, a, design, &report, out, err);
    remove_tree(a, aside, &(Err){});
    return ok;
}

// ---- cad_inspect and cad_look ---------------------------------------------------------------------------------------

static bool cad_inspect(const ToolContext *ctx, Arena *a, const Json *input, Json *out, Err *err) {
    InspectInput in = {};
    if (!tool_input(a, "cad_inspect", &inspect_input, input, &in, err)) return false;
    Str file;
    if (!step_file(ctx, a, in.file, &file, err)) return false;
    StrList args = {};
    arg(a, &args, S("inspect"));
    arg(a, &args, S("--file"));
    arg(a, &args, file);
    if (!step_files(ctx, a, S("--against"), &in.against, &args, err)) return false;
    if (str_is_some(in.compare_to)) {
        Str old;
        if (!step_file(ctx, a, in.compare_to, &old, err)) return false;
        arg(a, &args, S("--compare-to"));
        arg(a, &args, old);
    }
    return read_parts(ctx, a, args, out, err);
}

static bool cad_look(const ToolContext *ctx, Arena *a, const Json *input, Json *out, Err *err) {
    LookInput in = {};
    if (!tool_input(a, "cad_look", &look_input, input, &in, err)) return false;
    Str file, views;
    if (!step_file(ctx, a, in.file, &file, err)) return false;
    StrList args = {};
    arg(a, &args, S("look"));
    arg(a, &args, S("--file"));
    arg(a, &args, file);
    if (!views_arg(a, &in.views, &views, err)) return false;
    arg(a, &args, S("--views"));
    arg(a, &args, views);
    if (!step_files(ctx, a, S("--with"), &in.with, &args, err)) return false;
    if (in.zoom) {
        if (!(isfinite(in.zoom->size) && in.zoom->size > 0))
            return fail(a, err, TOOL_INVALID, "`zoom.size` must be more than 0 mm.");
        arg(a, &args, S("--zoom"));
        arg(a, &args, type_to_text(a, &zoom_type, in.zoom));
    }
    return read_parts(ctx, a, args, out, err);
}

void add_cad_tools(ToolRegistry *r, const ToolDeps *d) {
    add_cad_guide_tool(r);
    static const Tool tools[] = {
        {.name = "cad_build",
         .capability = CAP_RUN_CAD,
         .description = CAD_BUILD_DESCRIPTION,
         .input_schema =
             "{\"type\":\"object\",\"required\":[\"source\"],\"properties\":{\"source\":{\"type\":\"string\","
             "\"description\":\"" CAD_SOURCE_HELP
             "\"},\"name\":{\"type\":\"string\",\"pattern\":\"^[A-Za-z0-9_-]{1,64}$\",\"description\":\"Optional base name "
             "for the output files. Letters, digits, `_` and `-`. Defaults to the source file's name.\"},"
             "\"views\":{\"type\":\"array\",\"items\":{\"type\":\"string\"},\"minItems\":1,\"maxItems\":4,"
             "\"description\":\"Views to draw, all in one picture. Each is `front`, `back`, `left`, `right`, `top`, `bottom`, "
             "`iso`, `iso_back`, `iso_below`, or a cut through the part such as `x=10`, `y=0` or `z=2.5` (millimetres; the "
             "cut material is red).\"}},\"additionalProperties\":false}",
         .call = cad_build},
        {.name = "cad_inspect",
         .capability = CAP_RUN_CAD,
         .description =
             "Measure a finished part, exactly, from its STEP file: every hole and cylinder, where its flat faces are, and as "
             "it would print with Z up (area on the bed, overhangs, thinnest walls). With `against`, also the fit to other "
             "parts where they stand in the same coordinates, such as the phone a case goes around: how much they overlap and "
             "where, and for each face of the other part the smallest and largest gap to this part (negative where they "
             "overlap). With `compare_to`, also what differs from another version of the part. It reads any STEP file, so use "
             "it too on a part you did not make. It only reads.",
         .input_schema =
             "{\"type\":\"object\",\"required\":[\"file\"],\"properties\":{\"file\":{\"type\":\"string\","
             "\"description\":\"Absolute path to the part's .step file in your project.\"},\"against\":{\"type\":\"array\","
             "\"items\":{\"type\":\"string\"},\"maxItems\":8,\"description\":\"Absolute paths to the .step files of the "
             "things it has to fit.\"},\"compare_to\":{\"type\":\"string\",\"description\":\"Absolute path to the .step file "
             "of an older or other version of this part.\"}},\"additionalProperties\":false}",
         .annotations = READ_ONLY,
         .call = cad_inspect},
        {.name = "cad_look",
         .capability = CAP_RUN_CAD,
         .description =
             "Look at a finished part: a picture of its STEP file with rulers in millimetres and the hole ids (`H1`) that "
             "`cad_build` and `cad_inspect` list. Use it when the shape matters and numbers do not settle it: a complex or "
             "curved part, an unexpected `change`, the inside. A cut such as `y=0` shows the inside, and several views come "
             "in one picture. Pass `with` to draw other parts in place (orange), such as the phone in its case. For a size or "
             "a gap use `cad_inspect`; do not read it off the picture. Only you see the picture, not the person.",
         .input_schema =
             "{\"type\":\"object\",\"required\":[\"file\",\"views\"],\"properties\":{\"file\":{\"type\":\"string\","
             "\"description\":\"Absolute path to the part's .step file in your project.\"},\"views\":{\"type\":\"array\","
             "\"items\":{\"type\":\"string\"},\"minItems\":1,\"maxItems\":4,\"description\":\"Up to four views, all in one "
             "picture. Each is `front`, `back`, `left`, `right`, `top`, `bottom`, `iso`, `iso_back`, `iso_below`, or a cut "
             "through the part such as `x=10`, `y=0` or `z=2.5` (millimetres; the cut material is red).\"},"
             "\"with\":{\"type\":\"array\",\"items\":{\"type\":\"string\"},\"maxItems\":8,\"description\":\"Absolute paths to "
             "the .step files of other parts to draw with it.\"},\"zoom\":{\"type\":\"object\",\"required\":[\"at\",\"size\"],"
             "\"properties\":{\"at\":{\"type\":\"array\",\"items\":{\"type\":\"number\"},\"minItems\":3,\"maxItems\":3,"
             "\"description\":\"The point to look at: [x, y, z] in millimetres.\"},\"size\":{\"type\":\"number\","
             "\"exclusiveMinimum\":0,\"description\":\"How many millimetres around it the picture shows.\"}},"
             "\"additionalProperties\":false,\"description\":\"Look at a detail instead of the whole part.\"}},"
             "\"additionalProperties\":false}",
         .annotations = READ_ONLY,
         .call = cad_look},
    };
    for (size_t i = 0; i < COUNT_OF(tools); i++) {
        Err err = {};
        if (!tools_add(r, &tools[i], &err)) die("%.*s", STR_ARG(err.msg));
    }
}
