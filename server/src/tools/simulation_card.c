// `show_simulation`: the simulation card. The agent names the run and the file it wrote, says what to show, and gives a
// verdict; the server converts the file into the card's result format (`simres`), stores it as a blob and returns what
// the viewer (`apps/viewer.html`) draws. The run's question, decision and assumptions come from its record, so the card
// always says why the run exists.
#include "tools/internal.h"

#include <errno.h>
#include <math.h>

#define MAX_TITLE_CHARS 80
#define MAX_REASON_CHARS 160
#define MAX_LABEL_CHARS 40
#define MAX_UNIT_CHARS 16
#define MAX_RESULTS 4
#define MAX_FIELDS 4
#define MAX_SECTIONS 3
#define MAX_CONTEXT 4
#define MAX_LABELS 5
#define MAX_SEEDS 64
#define MAX_STEPS 200
// Largest result file read, in bytes.
#define MAX_RESULT_BYTES (2ULL * 1024 * 1024 * 1024)
// The default deformation makes the largest displacement this share of the model's size.
#define DEFORM_SHARE 0.08

// ---- input ----------------------------------------------------------------------------------------------------------

typedef enum View { VIEW_FIELD, VIEW_FLOW, VIEW_MOTION, VIEW_PLOT, VIEW_COMPARE } View;
static const char *const view_names[] = {"field", "flow", "motion", "plot", "compare"};
static const EnumName view_enum[] = {{VIEW_FIELD, "field"}, {VIEW_FLOW, "flow"},       {VIEW_MOTION, "motion"},
                                     {VIEW_PLOT, "plot"},   {VIEW_COMPARE, "compare"}, {0, nullptr}};
static const Type view_type = TYPE_ENUM(View, view_enum);

typedef enum Verdict { VERDICT_OK, VERDICT_FAILS, VERDICT_UNCLEAR } Verdict;
static const char *const verdict_names[] = {"ok", "fails", "unclear"};
static const EnumName verdict_enum[] = {
    {VERDICT_OK, "ok"}, {VERDICT_FAILS, "fails"}, {VERDICT_UNCLEAR, "unclear"}, {0, nullptr}};
static const Type verdict_type = TYPE_ENUM(Verdict, verdict_enum);

#define STRICT(ctype, rust_name, fields_)                                                                              \
    {.kind = K_STRUCT, .name = rust_name, .size = sizeof(ctype), .fields = fields_, .deny_unknown = true}

static const Type vec3 = TYPE_FIXED(T_F64, 3, sizeof(double));
static const Type vec3_list = TYPE_LIST(vec3);
static const Type opt_usize = {.kind = K_OPT, .size = sizeof(OptU64), .item = &T_USIZE};

typedef struct ResultInput {
    Str run_id, path, label;
} ResultInput;
static const Field result_fields[] = {FIELD(ResultInput, run_id, T_STR), FIELD(ResultInput, path, T_STR),
                                      FIELD(ResultInput, label, T_OPT_STR), FIELDS_END};
static const Type result_type = STRICT(ResultInput, "ResultInput", result_fields);
static const Type result_list = TYPE_LIST(result_type);

typedef struct FieldInput {
    Str array, component, label, unit;
    OptF64 factor;
} FieldInput;
static const Field field_fields[] = {FIELD(FieldInput, array, T_STR),      FIELD(FieldInput, component, T_OPT_STR),
                                     FIELD(FieldInput, label, T_OPT_STR),  FIELD(FieldInput, unit, T_OPT_STR),
                                     FIELD(FieldInput, factor, T_OPT_F64), FIELDS_END};
static const Type field_type = STRICT(FieldInput, "FieldInput", field_fields);
static const Type field_list = TYPE_LIST(field_type);

typedef struct ScaleInput {
    Str mode;
    OptF64 min, max, limit;
} ScaleInput;
static const Field scale_fields[] = {FIELD(ScaleInput, mode, T_OPT_STR), FIELD(ScaleInput, min, T_OPT_F64),
                                     FIELD(ScaleInput, max, T_OPT_F64), FIELD(ScaleInput, limit, T_OPT_F64),
                                     FIELDS_END};
static const Type scale_type = STRICT(ScaleInput, "ScaleInput", scale_fields);

typedef struct DeformInput {
    Str array;
    OptF64 scale;
} DeformInput;
static const Field deform_fields[] = {FIELD(DeformInput, array, T_STR), FIELD(DeformInput, scale, T_OPT_F64),
                                      FIELDS_END};
static const Type deform_type = STRICT(DeformInput, "DeformInput", deform_fields);
static const Type opt_deform = TYPE_PTR(deform_type);

typedef struct SectionInput {
    double origin[3], normal[3];
} SectionInput;
static const Field section_fields[] = {FIELD(SectionInput, origin, vec3), FIELD(SectionInput, normal, vec3),
                                       FIELDS_END};
static const Type section_type = STRICT(SectionInput, "SectionInput", section_fields);
static const Type section_list = TYPE_LIST(section_type);

typedef struct StreamInput {
    Str array;
    P3List seeds;
    OptU64 max_steps;
} StreamInput;
static const Field stream_fields[] = {FIELD(StreamInput, array, T_STR),
                                      FIELD_F(StreamInput, seeds, vec3_list, F_DEFAULT),
                                      FIELD(StreamInput, max_steps, opt_usize), FIELDS_END};
static const Type stream_type = STRICT(StreamInput, "StreamInput", stream_fields);
static const Type opt_stream = TYPE_PTR(stream_type);

typedef struct ContextInput {
    Str path, label;
} ContextInput;
static const Field context_fields[] = {FIELD(ContextInput, path, T_STR), FIELD(ContextInput, label, T_STR), FIELDS_END};
static const Type context_type = STRICT(ContextInput, "ContextInput", context_fields);
static const Type context_list = TYPE_LIST(context_type);

typedef struct LabelInput {
    double at[3];
    Str text;
} LabelInput;
static const Field label_fields[] = {FIELD(LabelInput, at, vec3), FIELD(LabelInput, text, T_STR), FIELDS_END};
static const Type label_type = STRICT(LabelInput, "LabelInput", label_fields);
static const Type label_list = TYPE_LIST(label_type);

typedef struct ShowInput {
    View view;
    Str title;
    LIST(ResultInput) results;
    Verdict verdict;
    Str reason;
    LIST(FieldInput) fields;
    ScaleInput scale;
    const DeformInput *deform;
    LIST(SectionInput) sections;
    const StreamInput *streamlines;
    OptBool surface;
    LIST(ContextInput) context;
    Json step;
    bool animate;
    Str camera;
    LIST(LabelInput) labels;
    OptU64 max_steps;
} ShowInput;
static const Field show_fields[] = {FIELD(ShowInput, view, view_type),
                                    FIELD(ShowInput, title, T_STR),
                                    FIELD(ShowInput, results, result_list),
                                    FIELD(ShowInput, verdict, verdict_type),
                                    FIELD(ShowInput, reason, T_STR),
                                    FIELD_F(ShowInput, fields, field_list, F_DEFAULT),
                                    FIELD_F(ShowInput, scale, scale_type, F_DEFAULT),
                                    FIELD(ShowInput, deform, opt_deform),
                                    FIELD_F(ShowInput, sections, section_list, F_DEFAULT),
                                    FIELD(ShowInput, streamlines, opt_stream),
                                    FIELD(ShowInput, surface, T_OPT_BOOL),
                                    FIELD_F(ShowInput, context, context_list, F_DEFAULT),
                                    FIELD(ShowInput, step, T_JSON),
                                    FIELD_F(ShowInput, animate, T_BOOL, F_DEFAULT),
                                    FIELD(ShowInput, camera, T_OPT_STR),
                                    FIELD_F(ShowInput, labels, label_list, F_DEFAULT),
                                    FIELD(ShowInput, max_steps, opt_usize),
                                    FIELDS_END};
static const Type show_input = STRICT(ShowInput, "Input", show_fields);

// ---- checks ---------------------------------------------------------------------------------------------------------

// A short, single-line text: trimmed, not empty, at most `max` characters.
static bool short_text(Arena *a, const char *what, Str s, size_t max, Str *out, Err *err) {
    Str t = str_trim(s);
    if (!t.len) return fail(a, err, TOOL_INVALID, "`%s` is empty.", what);
    size_t n = utf8_count(t);
    if (n > max || str_find_char(t, '\n') >= 0)
        return fail(a, err, TOOL_INVALID, "`%s` must be one line of at most %zu characters; it is %zu. Say it shorter.",
                    what, max, n);
    *out = t;
    return true;
}

static bool component(Arena *a, Str s, Component *out, Err *err) {
    static const struct {
        const char *name;
        Component c;
    } known[] = {{"auto", {COMP_AUTO, 0}},
                 {"magnitude", {COMP_MAGNITUDE, 0}},
                 {"x", {COMP_INDEX, 0}},
                 {"y", {COMP_INDEX, 1}},
                 {"z", {COMP_INDEX, 2}},
                 {"xx", {COMP_INDEX, 0}},
                 {"yy", {COMP_INDEX, 1}},
                 {"zz", {COMP_INDEX, 2}},
                 {"xy", {COMP_INDEX, 3}},
                 {"yz", {COMP_INDEX, 4}},
                 {"xz", {COMP_INDEX, 5}},
                 {"von_mises", {COMP_VON_MISES, 0}},
                 {"max_principal", {COMP_MAX_PRINCIPAL, 0}},
                 {"min_principal", {COMP_MIN_PRINCIPAL, 0}}};
    if (!str_is_some(s)) s = S("auto");
    for (size_t i = 0; i < COUNT_OF(known); i++)
        if (str_eq(s, str_from(known[i].name))) {
            *out = known[i].c;
            return true;
        }
    return fail(a, err, TOOL_INVALID,
                "`component` `%.*s` is not known. Use one of: auto, magnitude, x, y, z, xx, yy, zz, xy, yz, xz, "
                "von_mises, max_principal, min_principal.",
                STR_ARG(s));
}

static bool finite3(Arena *a, const char *what, const double v[3], Err *err) {
    if (isfinite(v[0]) && isfinite(v[1]) && isfinite(v[2])) return true;
    return fail(a, err, TOOL_INVALID, "`%s` must be three finite numbers.", what);
}

static Json finite_or_null(OptF64 v) { return v.has && isfinite(v.v) ? json_from_f64(v.v) : json_null(); }
static bool is_finite_value(OptF64 v) { return v.has && isfinite(v.v); }

static Json number3(Arena *a, const double v[3]) {
    Json out = json_arr();
    for (int i = 0; i < 3; i++) json_push(a, &out, json_from_f64(v[i]));
    return out;
}

// The key the conversion stores a requested field under, so `display.field` names it.
static Str field_name(Arena *a, const FieldRequest *f) {
    Str c;
    switch (f->component.kind) {
    case COMP_AUTO: return f->array;
    case COMP_MAGNITUDE: c = S("magnitude"); break;
    case COMP_INDEX: c = str_fmt(a, "component %zu", f->component.index); break;
    case COMP_VON_MISES: c = S("von Mises"); break;
    case COMP_MAX_PRINCIPAL: c = S("max principal"); break;
    case COMP_MIN_PRINCIPAL: c = S("min principal"); break;
    default: return f->array;
    }
    return str_fmt(a, "%.*s (%.*s)", STR_ARG(f->array), STR_ARG(c));
}

// The validated input: the conversion request (the same for every result) and what the card shows.
typedef struct Plan {
    ConvertRequest request;
    StreamRequest streamlines;
    Json display;
    OptF64 deform_scale;
} Plan;

static bool plan_step(Arena *a, const Json *v, Json *out, Err *err) {
    int64_t i;
    uint64_t u;
    if (v->type == J_NULL) {
        *out = json_lit("last");
    } else if (json_u64(v, &u)) {
        *out = json_from_u64(u);
    } else if (json_i64(v, &i) || v->type != J_STR) {
        return fail(a, err, TOOL_INVALID,
                    "The input to `show_simulation` could not be read: data did not match any variant of untagged enum "
                    "StepInput. Check the field names and types against the tool's input schema.");
    } else if (str_eq(v->s, S("first")) || str_eq(v->s, S("last"))) {
        *out = json_from_str(v->s);
    } else {
        return fail(a, err, TOOL_INVALID, "`step` `%.*s` is not known. Use `first`, `last` or a step number from 0.",
                    STR_ARG(v->s));
    }
    return true;
}

static bool plan(Arena *a, const ShowInput *in, Plan *out, Err *err) {
    size_t n = in->results.len;
    if (in->view == VIEW_COMPARE) {
        if (n < 2 || n > MAX_RESULTS)
            return fail(a, err, TOOL_INVALID, "`compare` shows 2 to %d results side by side; `results` has %zu.",
                        MAX_RESULTS, n);
    } else if (n != 1) {
        return fail(a, err, TOOL_INVALID,
                    "`%s` shows one result; `results` has %zu. To put variants side by side use `view: compare`.",
                    view_names[in->view], n);
    }
    if (in->fields.len > MAX_FIELDS) return fail(a, err, TOOL_INVALID, "At most %d `fields`.", MAX_FIELDS);
    if (in->sections.len > MAX_SECTIONS) return fail(a, err, TOOL_INVALID, "At most %d `sections`.", MAX_SECTIONS);
    if (in->context.len > MAX_CONTEXT) return fail(a, err, TOOL_INVALID, "At most %d `context` models.", MAX_CONTEXT);
    if (in->labels.len > MAX_LABELS)
        return fail(a, err, TOOL_INVALID, "At most %d `labels`: mark only what the verdict rests on.", MAX_LABELS);

    ConvertRequest req = convert_request(S(""));
    list_for(FieldInput, f, &in->fields) {
        FieldRequest r = {.array = str_trim(f->array), .factor = 1.0, .label = STR_NONE, .unit = STR_NONE};
        if (!r.array.len) return fail(a, err, TOOL_INVALID, "A field's `array` is empty.");
        if (!component(a, f->component, &r.component, err)) return false;
        if (str_is_some(f->label) && !short_text(a, "label", f->label, MAX_LABEL_CHARS, &r.label, err)) return false;
        if (str_is_some(f->unit) && !short_text(a, "unit", f->unit, MAX_UNIT_CHARS, &r.unit, err)) return false;
        if (f->factor.has) {
            if (!isfinite(f->factor.v) || f->factor.v == 0)
                return fail(a, err, TOOL_INVALID, "A field's `factor` must be a finite number other than 0.");
            r.factor = f->factor.v;
        }
        list_push(a, &req.fields, r);
    }
    if (in->deform) {
        req.deform = str_trim(in->deform->array);
        if (!req.deform.len) return fail(a, err, TOOL_INVALID, "`deform.array` is empty.");
        if (in->deform->scale.has) {
            double s = in->deform->scale.v;
            if (!(isfinite(s) && s > 0 && s <= 1e6))
                return fail(a, err, TOOL_INVALID, "`deform.scale` must be above 0 and at most 1e6.");
            out->deform_scale = in->deform->scale;
        }
    }
    list_for(SectionInput, s, &in->sections) {
        if (!finite3(a, "sections.normal", s->normal, err)) return false;
        if (s->normal[0] * s->normal[0] + s->normal[1] * s->normal[1] + s->normal[2] * s->normal[2] < 1e-24)
            return fail(a, err, TOOL_INVALID, "A section's `normal` must not be zero.");
        if (!finite3(a, "sections.origin", s->origin, err)) return false;
        CutPlane plane;
        memcpy(plane.origin.v, s->origin, sizeof(plane.origin.v));
        memcpy(plane.normal.v, s->normal, sizeof(plane.normal.v));
        list_push(a, &req.sections, plane);
    }
    if (in->streamlines) {
        const StreamInput *s = in->streamlines;
        if (s->seeds.len > MAX_SEEDS) return fail(a, err, TOOL_INVALID, "At most %d streamline `seeds`.", MAX_SEEDS);
        list_for(P3, p, &s->seeds) {
            if (!finite3(a, "streamlines.seeds", p->v, err)) return false;
        }
        uint64_t steps = s->max_steps.has ? s->max_steps.v : 2000;
        out->streamlines =
            (StreamRequest){.array = str_trim(s->array), .seeds = s->seeds, .max_steps = MIN(MAX(steps, 10), 20000)};
        req.streamlines = &out->streamlines;
    }
    req.surface = !in->surface.has || in->surface.v;
    if (in->max_steps.has) {
        if (in->max_steps.v < 1 || in->max_steps.v > MAX_STEPS)
            return fail(a, err, TOOL_INVALID, "`max_steps` must be 1 to %d.", MAX_STEPS);
        req.max_steps = in->max_steps.v;
    }

    const ScaleInput *scale = &in->scale;
    Str mode = scale->mode;
    if (!str_is_some(mode))
        mode = scale->limit.has ? S("limit") : scale->min.has || scale->max.has ? S("fixed") : S("auto");
    if (str_eq(mode, S("fixed"))) {
        if (!(is_finite_value(scale->min) && is_finite_value(scale->max) && scale->min.v < scale->max.v))
            return fail(a, err, TOOL_INVALID,
                        "`scale.mode: fixed` needs finite `min` and `max`, with `min` below `max`.");
    } else if (str_eq(mode, S("limit"))) {
        if (!is_finite_value(scale->limit))
            return fail(a, err, TOOL_INVALID,
                        "`scale.mode: limit` needs `limit`: the allowable value, such as the material's allowable "
                        "stress divided by the safety factor. Values above it are highlighted.");
    } else if (!str_eq(mode, S("auto"))) {
        return fail(a, err, TOOL_INVALID, "`scale.mode` `%.*s` is not known. Use `auto`, `fixed` or `limit`.",
                    STR_ARG(mode));
    }

    Json step;
    if (!plan_step(a, &in->step, &step, err)) return false;
    Str camera = str_is_some(in->camera) ? in->camera : S("iso");
    if (!(str_eq(camera, S("iso")) || str_eq(camera, S("top")) || str_eq(camera, S("front")) ||
          str_eq(camera, S("right"))))
        return fail(a, err, TOOL_INVALID, "`camera` `%.*s` is not known. Use `iso`, `top`, `front` or `right`.",
                    STR_ARG(camera));
    Json labels = json_arr();
    list_for(LabelInput, l, &in->labels) {
        Str text;
        if (!finite3(a, "labels.at", l->at, err)) return false;
        if (!short_text(a, "labels.text", l->text, MAX_LABEL_CHARS, &text, err)) return false;
        Json label = json_obj();
        json_set(a, &label, "at", number3(a, l->at));
        json_set(a, &label, "text", json_from_str(text));
        json_push(a, &labels, label);
    }

    Json shown = json_obj();
    json_set(a, &shown, "mode", json_from_str(mode));
    json_set(a, &shown, "min", finite_or_null(scale->min));
    json_set(a, &shown, "max", finite_or_null(scale->max));
    json_set(a, &shown, "limit", finite_or_null(scale->limit));
    Json display = json_obj();
    json_set(a, &display, "field", req.fields.len ? json_from_str(field_name(a, &req.fields.items[0])) : json_null());
    json_set(a, &display, "scale", shown);
    json_set(a, &display, "deform", json_null());
    json_set(a, &display, "step", step);
    json_set(a, &display, "animate", json_from_bool(in->animate));
    json_set(a, &display, "camera", json_from_str(camera));
    json_set(a, &display, "labels", labels);
    out->request = req;
    out->display = display;
    return true;
}

// A round number near `x`: 1, 2 or 5 times a power of ten.
static double nice(double x) {
    if (!(isfinite(x) && x > 0)) return 1.0;
    double p = pow(10.0, floor(log10(x)));
    double m = x / p;
    m = m < 1.5 ? 1.0 : m < 3.5 ? 2.0 : m < 7.5 ? 5.0 : 10.0;
    return m * p;
}

static double diagonal(const Box3 *b) {
    bool empty = false;
    for (int i = 0; i < 3; i++) empty |= b->min.v[i] > b->max.v[i];
    if (empty) return sqrt(3.0); // the unit box the card frames an empty result with
    double sum = 0;
    for (int i = 0; i < 3; i++) sum += (b->max.v[i] - b->min.v[i]) * (b->max.v[i] - b->min.v[i]);
    return sqrt(sum);
}

// ---- the tool -------------------------------------------------------------------------------------------------------

// A path the agent gave: absolute, or relative to the run's folder. Must resolve inside the allowed folders.
static bool resolve(const ToolContext *ctx, Arena *a, Str cwd, Str path, Str *out, Err *err) {
    Str full = path_join(a, cwd, str_trim(path));
    if (!resolve_existing(a, &ctx->roots, full, out, err)) return false;
    uint64_t size = 0;
    if (!file_size(*out, &size)) {
        Str why = os_error(a, errno);
        return fail(a, err, TOOL_FAILED, "Cannot read `%.*s`: %.*s", STR_ARG(*out), STR_ARG(why));
    }
    if (size > MAX_RESULT_BYTES)
        return fail(a, err, TOOL_INVALID,
                    "`%.*s` is %llu MB; the card reads at most %llu MB. Write fewer steps or a coarser mesh for the "
                    "picture.",
                    STR_ARG(*out), (unsigned long long)(size / 1000000),
                    (unsigned long long)(MAX_RESULT_BYTES / 1000000));
    return true;
}

typedef struct Converted {
    Str label; // STR_NONE: not given
    SimResult result;
} Converted;

static Json result_summary(Arena *a, Str label, const SimResult *r) {
    Json fields = json_arr();
    list_for(FieldInfo, f, &r->fields) {
        Json range = json_arr();
        json_push(a, &range, json_from_f64(f->range.v[0]));
        json_push(a, &range, json_from_f64(f->range.v[1]));
        Json field = json_obj();
        json_set(a, &field, "name", json_from_str(f->name));
        json_set(a, &field, "unit", json_from_str(f->unit));
        json_set(a, &field, "range", range);
        json_push(a, &fields, field);
    }
    Json notes = json_arr();
    list_for(Str, note, &r->notes) json_push(a, &notes, json_from_str(*note));
    Json out = json_obj();
    json_set(a, &out, "label", json_from_str(label));
    json_set(a, &out, "steps", json_from_u64(r->times.len));
    json_set(a, &out, "fields", fields);
    json_set(a, &out, "bodies", json_from_u64(r->bodies.len));
    json_set(a, &out, "particle_sets", json_from_u64(r->particles.len));
    json_set(a, &out, "series", json_from_u64(r->series.len));
    json_set(a, &out, "notes", notes);
    return out;
}

static bool show_simulation(const ToolContext *ctx, Arena *a, const Json *input, Json *out, Err *err) {
    ShowInput in = {};
    if (!tool_input(a, "show_simulation", &show_input, input, &in, err)) return false;
    Str title = {}, reason = {};
    if (!short_text(a, "title", in.title, MAX_TITLE_CHARS, &title, err)) return false;
    if (!short_text(a, "reason", in.reason, MAX_REASON_CHARS, &reason, err)) return false;
    Plan p = {};
    if (!plan(a, &in, &p, err)) return false;

    ConvertRequest request = p.request;
    list_for(ContextInput, c, &in.context) {
        ContextModel model;
        if (!resolve(ctx, a, S("/"), c->path, &model.path, err)) return false;
        if (!short_text(a, "context.label", c->label, MAX_LABEL_CHARS, &model.label, err)) return false;
        list_push(a, &request.context, model);
    }

    Converted *converted = NEW_N(a, Converted, in.results.len);
    const SimPurpose *purpose = nullptr;
    for (size_t i = 0; i < in.results.len; i++) {
        const ResultInput *r = &in.results.items[i];
        RunView view;
        Err e = {};
        if (!sim_run_get(ctx->deps->sim_runs, a, str_trim(r->run_id), &view, &e))
            return fail(a, err, sim_err_is_failure(e.kind) ? TOOL_FAILED : TOOL_INVALID, "%.*s", STR_ARG(e.msg));
        const RunRecord *run = &view.record;
        if (run->state == RUN_RUNNING)
            return fail(a, err, TOOL_INVALID,
                        "Run `%.*s` is still running, so its files may be half written. Wait for it with "
                        "`simulation_status` and show the result once it has ended.",
                        STR_ARG(run->id));
        if (!purpose) purpose = run->purpose;
        ConvertRequest req = request;
        if (!resolve(ctx, a, run->cwd, r->path, &req.path, err)) return false;
        SimResult *result = &converted[i].result;
        if (!simres_convert(a, &req, result, &e)) return fail(a, err, TOOL_INVALID, "%.*s", STR_ARG(e.msg));
        if (run->state != RUN_SUCCEEDED) {
            StrList notes = {};
            Str note = str_fmt(a, "Run %.*s ended `%s`, so this result may be incomplete.", STR_ARG(run->id),
                               enum_name(&T_RUN_STATE, run->state));
            list_push(a, &notes, note);
            list_for(Str, it, &result->notes) list_push(a, &notes, *it);
            result->notes = notes;
        }
        converted[i].label = STR_NONE;
        if (str_is_some(r->label) &&
            !short_text(a, "results.label", r->label, MAX_LABEL_CHARS, &converted[i].label, err))
            return false;
    }

    if (in.deform) {
        double scale = p.deform_scale.v;
        if (!p.deform_scale.has) {
            double max = 0, size = 0;
            for (size_t i = 0; i < in.results.len; i++) {
                max = fmax(max, simres_max_displacement(&converted[i].result));
                size = fmax(size, diagonal(&converted[i].result.bbox));
            }
            scale = max > 0 ? nice(fmax(DEFORM_SHARE * size / max, 1.0)) : 1.0;
        }
        Json deform = json_obj();
        json_set(a, &deform, "scale", json_from_f64(scale));
        json_set(a, &p.display, "deform", deform);
    }

    Json variants = json_arr(), summaries = json_arr();
    for (size_t i = 0; i < in.results.len; i++) {
        Buf bytes = {};
        JsonWriter w = jw_text(&bytes);
        simres_write(&w, &converted[i].result);
        Str data = buf_take(&bytes, a);
        BlobRef blob;
        Err e = {};
        if (!blob_put(a, ctx->deps->blobs, data, S("simulation-result.json"), S("application/json"), &blob, &e))
            return fail(a, err, TOOL_FAILED, "cannot store the result: %.*s", STR_ARG(e.msg));
        Str label = converted[i].label;
        if (!str_is_some(label)) label = in.results.len > 1 ? str_fmt(a, "variant %zu", i + 1) : title;
        json_push(a, &summaries, result_summary(a, label, &converted[i].result));
        Json args = json_obj();
        json_set(a, &args, "kind", json_lit("simulation"));
        json_set(a, &args, "sha256", json_from_str(blob.sha256));
        Json variant = json_obj();
        json_set(a, &variant, "label", json_from_str(label));
        json_set(a, &variant, "args", args);
        json_push(a, &variants, variant);
    }

    Json viewer = json_obj();
    json_set(a, &viewer, "kind", json_lit("simulation"));
    json_set(a, &viewer, "data_tool", json_lit("preview_data"));
    json_set(a, &viewer, "variants", variants);
    Json summary = json_obj();
    json_set(a, &summary, "question", json_from_str(purpose ? purpose->question : S("")));
    json_set(a, &summary, "decision", json_from_str(purpose ? purpose->decision : S("")));
    json_set(a, &summary, "assumptions", json_from_str(purpose ? purpose->assumptions : S("")));
    json_set(a, &summary, "verdict", json_lit(verdict_names[in.verdict]));
    json_set(a, &summary, "reason", json_from_str(reason));
    *out = json_obj();
    json_set(a, out, "viewer", viewer);
    json_set(a, out, "view", json_lit(view_names[in.view]));
    json_set(a, out, "title", json_from_str(title));
    json_set(a, out, "summary", summary);
    json_set(a, out, "display", p.display);
    json_set(a, out, "results", summaries);
    return true;
}

void add_simulation_card_tools(ToolRegistry *r, const ToolDeps *d) {
    static const Tool tool = {
        .name = "show_simulation",
        .capability = CAP_READ_WORKSPACE,
        .description =
            "Show the person a simulation result as a card: once per question, when there is a result worth showing, not "
            "after every run. Name the run (`run_id`) and the result file it wrote (`path`: absolute, or relative to the "
            "run's folder; .vtu .vtp .vtk .pvd .series .frd, or the JSON result format for motion and plots, or .csv for "
            "plots). The card shows the run's question, decision and assumptions; you add the `verdict` (`ok`, `fails`, "
            "`unclear`) and one line of `reason`. Views: `field` (stress, displacement, temperature on the part; `deform` "
            "for the deformed shape), `flow` (`sections` and `streamlines` through a CFD result), `motion` (bodies and "
            "particles over time), `plot` (values over time or a parameter), `compare` (2 to 4 variants side by side, one "
            "shared scale). Fields name an array of the file and a `component` (tensors: `von_mises` or a principal stress); "
            "`factor` converts units (1e-6 for Pa to MPa). `scale.mode: limit` with the allowable value highlights "
            "everything above it. `context` draws the CAD models the part fits around (STL) faintly. At most 5 short "
            "`labels`. Unknown arrays fail with the list of arrays the file has.",
        .input_schema =
            "{\"type\":\"object\",\"required\":[\"view\",\"title\",\"results\",\"verdict\",\"reason\"],"
            "\"properties\":{\"view\":{\"type\":\"string\",\"enum\":[\"field\",\"flow\",\"motion\",\"plot\",\"compare\"]},"
            "\"title\":{\"type\":\"string\",\"maxLength\":80,\"description\":\"Such as `Bracket, 50 N on the hook`.\"},"
            "\"results\":{\"type\":\"array\",\"minItems\":1,\"maxItems\":4,\"description\":\"One result; 2 to 4 for "
            "`compare`.\",\"items\":{\"type\":\"object\",\"required\":[\"run_id\",\"path\"],\"additionalProperties\":false,"
            "\"properties\":{\"run_id\":{\"type\":\"string\",\"description\":\"The run that wrote the file.\"},"
            "\"path\":{\"type\":\"string\",\"description\":\"The result file: absolute, or relative to the run's folder.\"},"
            "\"label\":{\"type\":\"string\",\"maxLength\":40,\"description\":\"For `compare`: the variant, such as `3 "
            "walls`.\"}}}},\"verdict\":{\"type\":\"string\",\"enum\":[\"ok\",\"fails\",\"unclear\"]},"
            "\"reason\":{\"type\":\"string\",\"maxLength\":160,\"description\":\"One line: why the verdict, such as `max 18 "
            "MPa, allowable 25 MPa`.\"},\"fields\":{\"type\":\"array\",\"maxItems\":4,\"description\":\"The fields to colour "
            "by, the first shown first. Omitted: chosen from the file.\",\"items\":{\"type\":\"object\","
            "\"required\":[\"array\"],\"additionalProperties\":false,\"properties\":{\"array\":{\"type\":\"string\","
            "\"description\":\"The array's name in the file.\"},\"component\":{\"type\":\"string\",\"enum\":[\"auto\","
            "\"magnitude\",\"x\",\"y\",\"z\",\"xx\",\"yy\",\"zz\",\"xy\",\"yz\",\"xz\",\"von_mises\",\"max_principal\","
            "\"min_principal\"]},\"label\":{\"type\":\"string\",\"maxLength\":40},\"unit\":{\"type\":\"string\","
            "\"maxLength\":16,\"description\":\"After `factor`.\"},\"factor\":{\"type\":\"number\","
            "\"description\":\"Multiplies every value: 1e-6 turns Pa into MPa.\"}}}},\"scale\":{\"type\":\"object\","
            "\"additionalProperties\":false,\"properties\":{\"mode\":{\"type\":\"string\",\"enum\":[\"auto\",\"fixed\","
            "\"limit\"]},\"min\":{\"type\":\"number\"},\"max\":{\"type\":\"number\"},\"limit\":{\"type\":\"number\","
            "\"description\":\"For `limit`: the allowable value, in the field's unit.\"}}},\"deform\":{\"type\":\"object\","
            "\"required\":[\"array\"],\"additionalProperties\":false,\"properties\":{\"array\":{\"type\":\"string\","
            "\"description\":\"The displacement array (3 components).\"},\"scale\":{\"type\":\"number\","
            "\"exclusiveMinimum\":0,\"description\":\"Omitted: chosen so the deformation is visible.\"}}},"
            "\"sections\":{\"type\":\"array\",\"maxItems\":3,\"items\":{\"type\":\"object\",\"required\":[\"origin\","
            "\"normal\"],\"additionalProperties\":false,\"properties\":{\"origin\":{\"type\":\"array\","
            "\"items\":{\"type\":\"number\"},\"minItems\":3,\"maxItems\":3},\"normal\":{\"type\":\"array\","
            "\"items\":{\"type\":\"number\"},\"minItems\":3,\"maxItems\":3}}}},\"streamlines\":{\"type\":\"object\","
            "\"required\":[\"array\"],\"additionalProperties\":false,\"properties\":{\"array\":{\"type\":\"string\","
            "\"description\":\"The velocity array (3 components).\"},\"seeds\":{\"type\":\"array\",\"maxItems\":64,"
            "\"items\":{\"type\":\"array\",\"items\":{\"type\":\"number\"},\"minItems\":3,\"maxItems\":3},"
            "\"description\":\"Start points. Omitted: along the bounding box diagonal.\"},"
            "\"max_steps\":{\"type\":\"integer\",\"minimum\":10,\"maximum\":20000}}},\"surface\":{\"type\":\"boolean\","
            "\"description\":\"Draw the part's outer surface (default true).\"},\"context\":{\"type\":\"array\","
            "\"maxItems\":4,\"description\":\"STL models drawn faintly around the result, in its coordinates.\","
            "\"items\":{\"type\":\"object\",\"required\":[\"path\",\"label\"],\"additionalProperties\":false,"
            "\"properties\":{\"path\":{\"type\":\"string\",\"description\":\"Absolute path of an STL.\"},"
            "\"label\":{\"type\":\"string\",\"maxLength\":40}}}},\"step\":{\"description\":\"`first`, `last` (default) or a "
            "step number from 0.\",\"oneOf\":[{\"type\":\"string\",\"enum\":[\"first\",\"last\"]},{\"type\":\"integer\","
            "\"minimum\":0}]},\"animate\":{\"type\":\"boolean\"},\"camera\":{\"type\":\"string\",\"enum\":[\"iso\",\"top\","
            "\"front\",\"right\"]},\"labels\":{\"type\":\"array\",\"maxItems\":5,\"items\":{\"type\":\"object\","
            "\"required\":[\"at\",\"text\"],\"additionalProperties\":false,\"properties\":{\"at\":{\"type\":\"array\","
            "\"items\":{\"type\":\"number\"},\"minItems\":3,\"maxItems\":3},\"text\":{\"type\":\"string\","
            "\"maxLength\":40}}}},\"max_steps\":{\"type\":\"integer\",\"minimum\":1,\"maximum\":200,\"description\":\"Most "
            "time steps kept (default 60).\"}},\"additionalProperties\":false}",
        .annotations = READ_ONLY,
        .meta = VIEWER_META,
        .call = show_simulation};
    Err err = {};
    if (!tools_add(r, &tool, &err)) die("%.*s", STR_ARG(err.msg));
}
