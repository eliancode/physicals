// From an engine's output file to the card's SimResult: read the file, pick the steps, build the objects (the outer
// surface, line cells, section planes, streamlines, context models) and sample the requested fields and the
// displacement onto them.
#include "simres/simres.h"

#include <math.h>

// Most numbers a converted result may hold. Mesh results keep fewer steps to stay below it; others are refused.
#define MAX_NUMBERS ((size_t)6000000)
#define MAX_SURFACE_TRIANGLES ((size_t)3000000)

const char *const RESULT_EXTENSIONS[] = {"vtu", "vtp", "vtk", "pvd", "series", "frd", "json", "csv", nullptr};

ConvertRequest convert_request(Str path) {
    return (ConvertRequest){.path = path, .deform = STR_NONE, .surface = true, .max_steps = DEFAULT_MAX_STEPS};
}

bool simres_convert(Arena *a, const ConvertRequest *r, SimResult *out, Err *err) {
    Str ext = path_ext(r->path);
    if (str_eq_nocase(ext, S("json"))) {
        if (!simres_read_json(a, r->path, out, err)) return false;
    } else if (str_eq_nocase(ext, S("csv"))) {
        if (!simres_read_csv(a, r->path, out, err)) return false;
    } else {
        Arena *scratch = arena_new();
        Dataset d = {};
        Err inner = {};
        bool ok = read_dataset(scratch, r->path, &d, &inner) && simres_from_dataset(a, &d, r, out, &inner);
        if (!ok && err) *err = (Err){inner.kind, str_dup(a, inner.msg)};
        arena_free(scratch);
        if (!ok) return false;
    }
    list_for(ContextModel, c, &r->context) {
        Object o = {};
        if (!simres_read_stl(a, c->path, &o, err)) return false;
        o.name = str_dup(a, c->label);
        o.role = ROLE_CONTEXT;
        list_push(a, &out->objects, o);
    }
    simres_bbox(out);
    size_t n = simres_numbers(out);
    if (n > MAX_NUMBERS)
        return fail(a, err, SIMRES_REQUEST,
                    "the result holds %zu numbers; the card takes at most %zu. Write fewer steps, fewer particles or a "
                    "coarser mesh for the picture",
                    n, MAX_NUMBERS);
    return true;
}

void pick_steps(Arena *a, size_t total, size_t count, SizeList *out) {
    size_t n = total <= count ? total : count <= 1 ? 1 : count;
    *out = (SizeList){NEW_N(a, size_t, n), 0, n};
    if (total <= count) {
        for (size_t i = 0; i < n; i++) out->items[out->len++] = i;
    } else if (count <= 1) {
        out->items[out->len++] = total - 1;
    } else {
        for (size_t i = 0; i < count; i++) {
            size_t step = (size_t)round((double)i * (double)(total - 1) / (double)(count - 1));
            if (!out->len || out->items[out->len - 1] != step) out->items[out->len++] = step;
        }
    }
}

// ---- the arrays of the file -----------------------------------------------------------------------------------------

typedef struct Found {
    const Array *array;
    bool is_cell;
} Found;

static const Array *find_in(const ArrayList *list, Str name, bool exact) {
    list_for(const Array, a, list) if (exact ? str_eq(a->name, name) : str_eq_nocase(a->name, name)) return a;
    return nullptr;
}

// The array `name` of a step: a point array, or a cell array. Exact names first, then any case.
static Found find(const Dataset *d, size_t step, Str name) {
    const Step *s = &d->steps.items[step];
    for (int exact = 1; exact >= 0; exact--) {
        const Array *a = find_in(&s->point_data, name, exact);
        if (a) return (Found){a, false};
        a = find_in(&s->cell_data, name, exact);
        if (a) return (Found){a, true};
    }
    return (Found){};
}

static size_t tuples(const Array *in) { return in->components ? in->values.len / in->components : 0; }

static bool no_array(Arena *a, const Dataset *d, Str name, Err *err) {
    if (!err) return false;
    StrList names = {};
    dataset_array_names(a, d, &names);
    Buf b = {};
    buf_str(&b, S("the result has no array `"));
    buf_str(&b, name);
    buf_str(&b, S("`. It has: "));
    buf_str(&b, str_join(a, names.items, names.len, S(", ")));
    *err = (Err){SIMRES_REQUEST, buf_take(&b, a)};
    return false;
}

// A 3-component array at every dataset point in `step`, in `scratch`.
static bool point_vectors(Arena *a, Arena *scratch, const Dataset *d, size_t step, Str name, Array *out, Err *err) {
    Found f = find(d, step, name);
    if (!f.array) return no_array(a, d, name, err);
    if (f.array->components != 3) {
        if (!err) return false;
        Buf b = {};
        buf_char(&b, '`');
        buf_str(&b, name);
        buf_fmt(&b, "` has %zu components; a displacement or velocity needs 3", f.array->components);
        *err = (Err){SIMRES_REQUEST, buf_take(&b, a)};
        return false;
    }
    if (f.is_cell)
        cell_to_point(scratch, d, f.array, out);
    else
        *out = *f.array;
    return true;
}

// The field's scalar at every dataset point in `step`, cell values averaged to points.
static bool point_scalar(Arena *a, Arena *scratch, const Dataset *d, size_t step, const FieldRequest *f, Found found,
                         F64List *out, Err *err) {
    Array averaged = {};
    const Array *in = found.array;
    if (found.is_cell) {
        cell_to_point(scratch, d, in, &averaged);
        in = &averaged;
    }
    Err inner = {};
    if (!array_scalar(scratch, in, f->component, out, &inner)) {
        if (err) *err = (Err){inner.kind, str_dup(a, inner.msg)};
        return false;
    }
    if (f->factor != 1.0)
        for (size_t i = 0; i < out->len; i++) out->items[i] *= f->factor;
    return true;
}

// ---- how an object's vertices take values from the dataset's points -------------------------------------------------

typedef enum SamplerKind { SAMPLE_POINTS, SAMPLE_EDGES, SAMPLE_WEIGHTS } SamplerKind;
typedef struct Sampler {
    SamplerKind kind;
    size_t count;              // vertices
    const uint32_t *ids;       // vertex i is dataset point ids[i]
    const CutPoint *edges;     // vertex i lies between two points
    const WeightList *weights; // vertex i is a mix of points
} Sampler;

// Point values as a column of a table: value i is values[i * stride].
typedef struct Column {
    const double *values;
    size_t len, stride;
} Column;

static double at(Column c, uint32_t i) { return i < c.len ? c.values[(size_t)i * c.stride] : (double)NAN; }

// Writes one number per vertex, `step` apart.
static void sample(const Sampler *s, Column full, float *out, size_t step) {
    switch (s->kind) {
    case SAMPLE_POINTS:
        for (size_t i = 0; i < s->count; i++) out[i * step] = (float)at(full, s->ids[i]);
        break;
    case SAMPLE_EDGES:
        for (size_t i = 0; i < s->count; i++) {
            CutPoint e = s->edges[i];
            out[i * step] = (float)((1.0 - e.t) * at(full, e.a) + e.t * at(full, e.b));
        }
        break;
    case SAMPLE_WEIGHTS:
        for (size_t i = 0; i < s->count; i++) {
            double sum = -0.0; // where Rust's sum starts, which shows in the sign of a zero
            list_for(const Weight, w, &s->weights[i]) sum += w->w * at(full, w->point);
            out[i * step] = (float)sum;
        }
        break;
    }
}

typedef struct Part {
    Object object;
    Sampler sampler;
} Part;
typedef LIST(Part) PartList;

static F32List floats(Arena *a, size_t n) { return (F32List){NEW_N(a, float, n), n, n}; }

static F32List positions(Arena *a, const Dataset *d, const uint32_t *ids, size_t n) {
    F32List out = floats(a, n * 3);
    for (size_t i = 0; i < n; i++)
        for (int k = 0; k < 3; k++) out.items[i * 3 + k] = (float)d->points.items[ids[i]].v[k];
    return out;
}

// The outer surface and the line cells.
static bool surface_parts(Arena *a, const Dataset *d, PartList *parts, Err *err) {
    Surface surface;
    boundary_surface(a, d, &surface);
    size_t triangles = surface.triangles.len;
    if (triangles > MAX_SURFACE_TRIANGLES)
        return fail(a, err, SIMRES_REQUEST,
                    "the outer surface has %zu triangles; the card draws at most %zu. Use a coarser mesh for the "
                    "picture, or show sections only (`surface: false`)",
                    triangles, MAX_SURFACE_TRIANGLES);
    if (triangles) {
        // The points the surface uses, in the order it first uses them.
        uint32_t *local = xmalloc(d->points.len * sizeof(*local));
        memset(local, 0xff, d->points.len * sizeof(*local));
        U32List flat = {NEW_N(a, uint32_t, triangles * 3), triangles * 3, triangles * 3};
        Buf ids = {};
        uint32_t used = 0;
        for (size_t i = 0; i < flat.len; i++) {
            uint32_t p = surface.triangles.items[i / 3].v[i % 3];
            if (local[p] == UINT32_MAX) {
                local[p] = used++;
                buf_add(&ids, &p, sizeof(p));
            }
            flat.items[i] = local[p];
        }
        Part part = {.object = {.name = S("part"), .role = ROLE_PART, .triangles = flat},
                     .sampler = {.kind = SAMPLE_POINTS, .count = used}};
        part.sampler.ids = arena_copy(a, ids.ptr, ids.len);
        part.object.positions = positions(a, d, part.sampler.ids, used);
        list_push(a, parts, part);
        buf_free(&ids);
        free(local);
    }
    U32Lists strips;
    line_strips(a, d, &strips);
    if (strips.len) {
        // Line vertices are listed per strip, so a point shared by two strips appears twice.
        size_t n = 0;
        list_for(U32List, s, &strips) n += s->len;
        uint32_t *ids = NEW_N(a, uint32_t, n);
        U32List offsets = {NEW_N(a, uint32_t, strips.len + 1), strips.len + 1, strips.len + 1};
        size_t fill = 0;
        for (size_t i = 0; i < strips.len; i++) {
            offsets.items[i] = (uint32_t)fill;
            memcpy(ids + fill, strips.items[i].items, strips.items[i].len * sizeof(*ids));
            fill += strips.items[i].len;
        }
        offsets.items[strips.len] = (uint32_t)fill;
        Part part = {.object = {.name = S("lines"), .role = ROLE_LINES, .strips = offsets},
                     .sampler = {.kind = SAMPLE_POINTS, .count = n, .ids = ids}};
        part.object.positions = positions(a, d, ids, n);
        list_push(a, parts, part);
    }
    return true;
}

static void section_parts(Arena *a, const Dataset *d, const CutPlaneList *planes, PartList *parts, StrList *notes) {
    for (size_t i = 0; i < planes->len; i++) {
        Section s;
        plane_section(a, d, planes->items[i], &s);
        if (!s.triangles.len) {
            list_push(a, notes, str_fmt(a, "Section %zu does not cut the mesh.", i + 1));
            continue;
        }
        if (s.skipped_cells)
            list_push(a, notes,
                      str_fmt(a, "Section %zu leaves out %zu polyhedral cells, so it may have holes.", i + 1,
                              s.skipped_cells));
        Part part = {.object = {.name = str_fmt(a, "section %zu", i + 1), .role = ROLE_SECTION},
                     .sampler = {.kind = SAMPLE_EDGES, .count = s.positions.len, .edges = s.interp.items}};
        part.object.positions = floats(a, s.positions.len * 3);
        for (size_t v = 0; v < s.positions.len * 3; v++)
            part.object.positions.items[v] = (float)s.positions.items[v / 3].v[v % 3];
        size_t n = s.triangles.len * 3;
        part.object.triangles = (U32List){NEW_N(a, uint32_t, n), n, n};
        for (size_t v = 0; v < n; v++) part.object.triangles.items[v] = s.triangles.items[v / 3].v[v % 3];
        list_push(a, parts, part);
    }
}

static bool stream_part(Arena *a, Arena *scratch, const Dataset *d, const StreamRequest *sr, PartList *parts,
                        StrList *notes, Err *err) {
    Array v = {};
    if (!point_vectors(a, scratch, d, d->steps.len - 1, sr->array, &v, err)) return false;
    size_t n = tuples(&v);
    P3List velocity = {NEW_N(scratch, P3, n), n, n};
    for (size_t i = 0; i < n; i++) memcpy(velocity.items[i].v, v.values.items + i * 3, sizeof(velocity.items[i].v));

    StreamOptions options = {
        .seeds = sr->seeds, .max_steps = MAX(sr->max_steps, 10), .step_fraction = 0.3, .both_directions = true};
    if (!sr->seeds.len) { // along the diagonal of the mesh's bounding box
        P3 lo = {{INFINITY, INFINITY, INFINITY}}, hi = {{-INFINITY, -INFINITY, -INFINITY}}, from, to;
        list_for(const P3, p, &d->points) {
            for (int k = 0; k < 3; k++) {
                lo.v[k] = fmin(lo.v[k], p->v[k]);
                hi.v[k] = fmax(hi.v[k], p->v[k]);
            }
        }
        for (int k = 0; k < 3; k++) {
            from.v[k] = lo.v[k] + 0.05 * (hi.v[k] - lo.v[k]);
            to.v[k] = lo.v[k] + 0.95 * (hi.v[k] - lo.v[k]);
        }
        seeds_on_line(scratch, from, to, 24, &options.seeds);
    }
    StreamlineList lines;
    streamlines(a, d, &velocity, &options, &lines);
    if (!lines.len) {
        list_push(a, notes,
                  S("No streamline could be traced: the seeds are outside the mesh or the flow is zero there."));
        return true;
    }
    size_t total = 0;
    list_for(Streamline, l, &lines) total += l->points.len;
    Part part = {.object = {.name = S("streamlines"), .role = ROLE_STREAMLINES},
                 .sampler = {.kind = SAMPLE_WEIGHTS, .count = total}};
    part.object.positions = floats(a, total * 3);
    part.object.strips = (U32List){NEW_N(a, uint32_t, lines.len + 1), lines.len + 1, lines.len + 1};
    WeightList *weights = NEW_N(a, WeightList, total);
    size_t fill = 0;
    for (size_t i = 0; i < lines.len; i++) {
        const Streamline *l = &lines.items[i];
        part.object.strips.items[i] = (uint32_t)fill;
        for (size_t p = 0; p < l->points.len; p++, fill++) {
            for (int k = 0; k < 3; k++) part.object.positions.items[fill * 3 + k] = (float)l->points.items[p].v[k];
            weights[fill] = l->weights.items[p];
        }
    }
    part.object.strips.items[lines.len] = (uint32_t)fill;
    part.sampler.weights = weights;
    if (d->steps.len > 1) {
        Buf b = {};
        buf_str(&b, S("Streamlines follow `"));
        buf_str(&b, sr->array);
        buf_str(&b, S("` at the last step."));
        list_push(a, notes, buf_take(&b, a));
    }
    list_push(a, parts, part);
    return true;
}

// ---- fields ---------------------------------------------------------------------------------------------------------

typedef LIST(FieldRequest) FieldRequests;

static bool is_id_array(Arena *scratch, Str name) {
    Str n = str_lower(scratch, name);
    return str_ends(n, S("ids")) || str_ends(n, S("_id")) || str_starts(n, S("vtk")) || str_eq(n, S("id"));
}

// Up to four arrays of the first step that make sense as colours, points first. Id arrays are left out.
static void auto_fields(Arena *a, Arena *scratch, const Dataset *d, FieldRequests *out) {
    const Step *step = &d->steps.items[0];
    const ArrayList *lists[] = {&step->point_data, &step->cell_data};
    for (int l = 0; l < 2; l++) {
        list_for(const Array, array, lists[l]) {
            size_t c = array->components;
            if (out->len == 4) return;
            if ((c != 1 && c != 3 && c != 6 && c != 9) || is_id_array(scratch, array->name)) continue;
            bool seen = false;
            list_for(FieldRequest, f, out) seen = seen || str_eq(f->array, array->name);
            if (seen) continue;
            FieldRequest f = {.array = array->name, .factor = 1.0};
            Buf label = {};
            buf_str(&label, array->name);
            if (c == 3) buf_str(&label, S(" (magnitude)"));
            if (c == 6 || c == 9) buf_str(&label, S(" (von Mises)"));
            f.label = buf_take(&label, a);
            list_push(a, out, f);
        }
    }
}

// The key a field is stored under: the array name, plus the component when it is not the array's own scalar.
static Str field_key(Arena *a, const FieldRequest *f) {
    Str c;
    switch (f->component.kind) {
    case COMP_MAGNITUDE: c = S("magnitude"); break;
    case COMP_INDEX: c = str_fmt(a, "component %zu", f->component.index); break;
    case COMP_VON_MISES: c = S("von Mises"); break;
    case COMP_MAX_PRINCIPAL: c = S("max principal"); break;
    case COMP_MIN_PRINCIPAL: c = S("min principal"); break;
    default: return str_dup(a, f->array);
    }
    Buf b = {};
    buf_str(&b, f->array);
    buf_str(&b, S(" ("));
    buf_str(&b, c);
    buf_char(&b, ')');
    return buf_take(&b, a);
}

// The steps of the field `key` on an object, whose fields are kept sorted by key.
static F32Steps *field_steps(Arena *a, Object *o, Str key) {
    size_t lo = 0, hi = o->values.len;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (str_cmp(o->values.items[mid].key, key) < 0)
            lo = mid + 1;
        else
            hi = mid;
    }
    if (lo == o->values.len || !str_eq(o->values.items[lo].key, key)) {
        list_push(a, &o->values, (FieldValues){});
        memmove(o->values.items + lo + 1, o->values.items + lo, (o->values.len - 1 - lo) * sizeof(FieldValues));
        o->values.items[lo] = (FieldValues){.key = key};
    }
    return &o->values.items[lo].steps;
}

static bool sample_fields(Arena *a, Arena *scratch, const Dataset *d, const FieldRequests *fields,
                          const SizeList *chosen, PartList *parts, SimResult *r, Err *err) {
    list_for(const FieldRequest, f, fields) {
        Str key = field_key(a, f);
        bool found = false;
        for (size_t s = 0; s < chosen->len; s++) {
            arena_reset(scratch);
            size_t step = chosen->items[s];
            Found in = find(d, step, f->array);
            F64List full = {}; // stays empty, so every vertex gets NaN, when this step lacks the array
            if (in.array) {
                if (!point_scalar(a, scratch, d, step, f, in, &full, err)) return false;
                found = true;
            }
            list_for(Part, p, parts) {
                F32List values = floats(a, p->sampler.count);
                sample(&p->sampler, (Column){full.items, full.len, 1}, values.items, 1);
                list_push(a, field_steps(a, &p->object, key), values);
            }
        }
        if (!found) return no_array(a, d, f->array, err);
        FieldInfo info = {.name = key,
                          .label = str_is_some(f->label) ? str_dup(a, f->label) : key,
                          .unit = str_is_some(f->unit) ? str_dup(a, f->unit) : S("")};
        list_push(a, &r->fields, info);
    }
    return true;
}

static bool sample_displacement(Arena *a, Arena *scratch, const Dataset *d, Str name, const SizeList *chosen,
                                PartList *parts, Err *err) {
    for (size_t s = 0; s < chosen->len; s++) {
        arena_reset(scratch);
        Array v = {};
        if (!point_vectors(a, scratch, d, chosen->items[s], name, &v, err)) return false;
        list_for(Part, p, parts) {
            F32List out = floats(a, p->sampler.count * 3);
            for (size_t c = 0; c < 3; c++) {
                Column column = {v.values.len ? v.values.items + c : nullptr, tuples(&v), 3};
                sample(&p->sampler, column, out.items + c, 3);
            }
            list_push(a, &p->object.displacement, out);
        }
    }
    return true;
}

// ---- the whole result -----------------------------------------------------------------------------------------------

static bool build(Arena *a, Arena *scratch, const Dataset *d, const ConvertRequest *r, SimResult *out, Err *err) {
    PartList parts = {};
    if (r->surface && !surface_parts(a, d, &parts, err)) return false;
    section_parts(a, d, &r->sections, &parts, &out->notes);

    FieldRequests fields = {};
    if (r->fields.len) {
        fields.items = r->fields.items;
        fields.len = fields.cap = r->fields.len;
    } else {
        auto_fields(a, scratch, d, &fields);
    }
    if (r->streamlines && !stream_part(a, scratch, d, r->streamlines, &parts, &out->notes, err)) return false;

    // Keep as many steps as the size budget allows.
    size_t vertices = 0;
    list_for(Part, p, &parts) vertices += p->sampler.count;
    size_t per_step = vertices * (fields.len + (str_is_some(r->deform) ? 3 : 0));
    size_t fixed = vertices * 3;
    size_t budget = (fixed < MAX_NUMBERS ? MAX_NUMBERS - fixed : 0) / MAX(per_step, 1);
    size_t keep = MIN(MAX(r->max_steps, 1), MAX(budget, 1));
    size_t steps = d->steps.len;
    SizeList chosen;
    pick_steps(a, steps, keep, &chosen);
    if (chosen.len < steps)
        list_push(
            a, &out->notes,
            str_fmt(a, "Showing %zu of %zu steps, evenly spaced, with the first and the last.", chosen.len, steps));
    out->times = (F64List){NEW_N(a, double, chosen.len), chosen.len, chosen.len};
    for (size_t i = 0; i < chosen.len; i++) out->times.items[i] = d->steps.items[chosen.items[i]].time;

    if (!sample_fields(a, scratch, d, &fields, &chosen, &parts, out, err)) return false;
    if (str_is_some(r->deform) && !sample_displacement(a, scratch, d, r->deform, &chosen, &parts, err)) return false;

    list_for(Part, p, &parts) list_push(a, &out->objects, p->object);
    if (!out->objects.len)
        return fail(a, err, SIMRES_REQUEST,
                    "nothing to draw: the mesh has no surface, no line cells, and no section or streamline was made");
    simres_ranges(a, out);
    simres_bbox(out);
    return true;
}

bool simres_from_dataset(Arena *a, const Dataset *d, const ConvertRequest *r, SimResult *out, Err *err) {
    if (!d->steps.len) return fail(a, err, SIMRES_INVALID, "the result is not valid: no time step");
    simres_init(a, out);
    Arena *scratch = arena_new();
    bool ok = build(a, scratch, d, r, out, err);
    arena_free(scratch);
    return ok;
}
