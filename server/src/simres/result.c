// SimResult: the one result format the card draws, the numbers derived from it, and reading a stored one. Writing it,
// stored and as pages, is in pages.c.
#include "simres/simres.h"

#include <math.h>

static const char *const ROLE_NAMES[] = {"part", "section", "streamlines", "lines", "context", "body"};
static const char *const SHAPE_NAMES[] = {"box", "sphere", "capsule", "cylinder", "mesh"};

void simres_init(Arena *a, SimResult *r) {
    *r = (SimResult){.format = S(RESULT_FORMAT), .version = RESULT_VERSION, .time_unit = S("s")};
    list_push(a, &r->times, 0.0);
    for (int i = 0; i < 3; i++) {
        r->bbox.min.v[i] = INFINITY;
        r->bbox.max.v[i] = -INFINITY;
    }
}

// ---- derived numbers ------------------------------------------------------------------------------------------------
static void box_add(Box3 *b, double x, double y, double z) {
    double p[3] = {x, y, z};
    for (int i = 0; i < 3; i++) {
        if (!isfinite(p[i])) continue;
        b->min.v[i] = fmin(b->min.v[i], p[i]);
        b->max.v[i] = fmax(b->max.v[i], p[i]);
    }
}

static void box_add_points(Box3 *b, const F32List *xyz) {
    for (size_t i = 0; i < xyz->len / 3; i++) {
        const float *p = xyz->items + i * 3;
        box_add(b, p[0], p[1], p[2]);
    }
}

// How far a body's shape reaches from its pose.
static double body_reach(const SimResult *r, const BodyShape *s) {
    switch (s->kind) {
    case SHAPE_BOX: return sqrt(s->size[0] * s->size[0] + s->size[1] * s->size[1] + s->size[2] * s->size[2]) / 2.0;
    case SHAPE_SPHERE: return s->radius;
    case SHAPE_CAPSULE: return s->radius + s->length / 2.0;
    case SHAPE_CYLINDER: return sqrt(s->radius * s->radius + s->length * s->length / 4.0);
    case SHAPE_MESH: break;
    }
    if (s->object >= r->objects.len) return 0.0;
    const F32List *xyz = &r->objects.items[s->object].positions;
    double reach = 0.0;
    for (size_t i = 0; i < xyz->len / 3; i++) {
        const float *p = xyz->items + i * 3;
        float square = p[0] * p[0] + p[1] * p[1] + p[2] * p[2];
        reach = fmax(reach, sqrt((double)square));
    }
    return reach;
}

// From the objects (in their rest shape), the particles and the body positions.
void simres_bbox(SimResult *r) {
    Box3 b = {{{INFINITY, INFINITY, INFINITY}}, {{-INFINITY, -INFINITY, -INFINITY}}};
    list_for(Object, o, &r->objects) {
        if (o->role != ROLE_BODY) box_add_points(&b, &o->positions);
    }
    list_for(ParticleSet, s, &r->particles) { list_for(F32List, step, &s->positions) box_add_points(&b, step); }
    list_for(Body, body, &r->bodies) {
        double reach = body_reach(r, &body->shape);
        for (size_t i = 0; i < body->poses.len / 7; i++) {
            const float *p = body->poses.items + i * 7;
            box_add(&b, p[0] + -reach, p[1] + -reach, p[2] + -reach);
            box_add(&b, p[0] + reach, p[1] + reach, p[2] + reach);
        }
    }
    // A unit box when nothing was added, so the card always has a frame.
    for (int i = 0; i < 3; i++) {
        if (b.min.v[i] > b.max.v[i]) {
            b = (Box3){{{0, 0, 0}}, {{1, 1, 1}}};
            break;
        }
    }
    r->bbox = b;
}

static const FieldValues *object_values(const Object *o, Str key) {
    list_for(FieldValues, f, &o->values) {
        if (str_eq(f->key, key)) return f;
    }
    return nullptr;
}

static Range fixed_range(Range r) { return r.v[0] <= r.v[1] ? r : (Range){{0.0, 0.0}}; }

void simres_ranges(Arena *a, SimResult *r) {
    list_for(FieldInfo, f, &r->fields) {
        size_t n = r->times.len;
        Range *steps = NEW_N(a, Range, n);
        for (size_t s = 0; s < n; s++) steps[s] = (Range){{INFINITY, -INFINITY}};
        list_for(Object, o, &r->objects) {
            const FieldValues *values = object_values(o, f->name);
            if (!values) continue;
            for (size_t s = 0; s < MIN(values->steps.len, n); s++) {
                list_for(float, v, &values->steps.items[s]) {
                    if (!isfinite(*v)) continue;
                    steps[s].v[0] = fmin(steps[s].v[0], (double)*v);
                    steps[s].v[1] = fmax(steps[s].v[1], (double)*v);
                }
            }
        }
        Range all = {{INFINITY, -INFINITY}};
        for (size_t s = 0; s < n; s++) {
            all.v[0] = fmin(all.v[0], steps[s].v[0]);
            all.v[1] = fmax(all.v[1], steps[s].v[1]);
            steps[s] = fixed_range(steps[s]);
        }
        f->range = fixed_range(all);
        f->step_ranges.items = steps;
        f->step_ranges.len = f->step_ranges.cap = n;
    }
}

static size_t steps_numbers(const F32Steps *steps) {
    size_t n = 0;
    list_for(F32List, s, steps) n += s->len;
    return n;
}

size_t simres_numbers(const SimResult *r) {
    size_t n = 0;
    list_for(Object, o, &r->objects) {
        n += o->positions.len + o->triangles.len + o->strips.len + steps_numbers(&o->displacement);
        list_for(FieldValues, f, &o->values) n += steps_numbers(&f->steps);
    }
    list_for(Body, b, &r->bodies) n += b->poses.len;
    list_for(ParticleSet, p, &r->particles) n += steps_numbers(&p->positions);
    list_for(Plot, s, &r->series) n += s->x.len * 2;
    return n;
}

double simres_max_displacement(const SimResult *r) {
    double max = 0.0;
    list_for(Object, o, &r->objects) {
        list_for(F32List, step, &o->displacement) {
            for (size_t i = 0; i < step->len / 3; i++) {
                const float *v = step->items + i * 3;
                float square = v[0] * v[0] + v[1] * v[1] + v[2] * v[2];
                double length = sqrt((double)square);
                if (isfinite(length)) max = fmax(max, length);
            }
        }
    }
    return max;
}

// ---- reading a stored result ----------------------------------------------------------------------------------------
// Read as it streams by: a tree of millions of numbers would be many times the size of the result. Unknown keys are
// ignored and every key below is required, as serde read it, except that null is read back as NaN (the writer turns NaN
// and infinities into null).
typedef struct Rd {
    JsonParser p;
    Arena *a; // the result
    Str msg;  // what was wrong with the data; empty when the parser failed
} Rd;

[[gnu::format(printf, 2, 3)]] static bool bad(Rd *r, const char *fmt, ...) {
    va_list args;
    va_start(args, fmt);
    r->msg = str_vfmt(r->a, fmt, args);
    va_end(args);
    return false;
}

static bool open_value(Rd *r, char bracket) {
    if (jp_peek(&r->p) != bracket) return bad(r, "expected %s", bracket == '[' ? "a sequence" : "a map");
    return jp_enter(&r->p);
}

// Loops over an array after open_value: false at the end or on an error, which *ok tells apart.
static bool next_item(Rd *r, bool *first, bool *ok) {
    bool more = false;
    *ok = jp_seq_next(&r->p, first, &more);
    if (*ok && more) return true;
    if (*ok) *ok = jp_end_seq(&r->p);
    return false;
}

static bool next_member(Rd *r, bool *first, Str *name, bool *ok) {
    bool more = false;
    *ok = jp_map_next(&r->p, first, &more);
    if (*ok && more) {
        *ok = jp_string(&r->p, name) && jp_colon(&r->p);
        return *ok;
    }
    if (*ok) *ok = jp_end_map(&r->p);
    return false;
}

static bool read_scalar(Rd *r, Json *out) {
    int c = jp_peek(&r->p);
    if (c == 'n') {
        *out = json_null();
        return jp_ident(&r->p, "null");
    }
    if (c != '-' && !(c >= '0' && c <= '9')) return bad(r, "expected a number");
    return jp_number(&r->p, out);
}

static bool read_f64(Rd *r, double *out) {
    Json v = {};
    if (!read_scalar(r, &v)) return false;
    if (!json_f64(&v, out)) *out = NAN;
    return true;
}

static bool read_f32(Rd *r, float *out) {
    Json v = {};
    if (!read_scalar(r, &v)) return false;
    // Integers go to float in one rounding, as serde converts them.
    *out = v.type == J_INT ? (float)v.i : v.type == J_UINT ? (float)v.u : v.type == J_FLOAT ? (float)v.f : NAN;
    return true;
}

static bool read_index(Rd *r, uint64_t max, uint64_t *out) {
    Json v = {};
    if (!read_scalar(r, &v)) return false;
    if (!json_u64(&v, out) || *out > max)
        return bad(r, "expected a whole number from 0 to %llu", (unsigned long long)max);
    return true;
}

static bool read_str(Rd *r, Str *out) {
    if (jp_peek(&r->p) != '"') return bad(r, "expected a string");
    Str s;
    if (!jp_string(&r->p, &s)) return false;
    *out = str_dup(r->a, s);
    return true;
}

static bool read_fixed(Rd *r, double *out, size_t n) {
    if (!open_value(r, '[')) return false;
    size_t i = 0;
    bool ok = true;
    for (bool first = true; next_item(r, &first, &ok); i++) {
        if (i >= n) return bad(r, "expected an array of length %zu", n);
        if (!read_f64(r, &out[i])) return false;
    }
    return ok && (i == n || bad(r, "expected an array of length %zu", n));
}

static bool read_doubles(Rd *r, F64List *out) {
    if (!open_value(r, '[')) return false;
    bool ok = true;
    for (bool first = true; next_item(r, &first, &ok);) {
        double v;
        if (!read_f64(r, &v)) return false;
        list_push(r->a, out, v);
    }
    return ok;
}

static bool read_floats(Rd *r, F32List *out) {
    if (!open_value(r, '[')) return false;
    bool ok = true;
    for (bool first = true; next_item(r, &first, &ok);) {
        float v;
        if (!read_f32(r, &v)) return false;
        list_push(r->a, out, v);
    }
    return ok;
}

static bool read_u32s(Rd *r, U32List *out) {
    if (!open_value(r, '[')) return false;
    bool ok = true;
    for (bool first = true; next_item(r, &first, &ok);) {
        uint64_t v;
        if (!read_index(r, UINT32_MAX, &v)) return false;
        list_push(r->a, out, (uint32_t)v);
    }
    return ok;
}

static bool read_steps(Rd *r, F32Steps *out) {
    if (!open_value(r, '[')) return false;
    bool ok = true;
    for (bool first = true; next_item(r, &first, &ok);) {
        F32List step = {};
        if (!read_floats(r, &step)) return false;
        list_push(r->a, out, step);
    }
    return ok;
}

// An object with known keys. `read` reads the value of names[i]; keys past `required` may be absent.
typedef bool (*ReadKey)(Rd *r, size_t i, void *out);
static bool read_record(Rd *r, const char *const *names, size_t n, size_t required, ReadKey read, void *out) {
    if (!open_value(r, '{')) return false;
    unsigned seen = 0;
    bool ok = true;
    Str name = {};
    for (bool first = true; next_member(r, &first, &name, &ok);) {
        size_t i = 0;
        while (i < n && !str_eq(name, str_from(names[i]))) i++;
        if (i == n) {
            if (!jp_ignore(&r->p)) return false;
            continue;
        }
        if (seen & (1U << i)) return bad(r, "duplicate field `%s`", names[i]);
        seen |= 1U << i;
        if (!read(r, i, out)) return false;
    }
    for (size_t i = 0; ok && i < required; i++)
        if (!(seen & (1U << i))) return bad(r, "missing field `%s`", names[i]);
    return ok;
}

static int by_key(const void *a, const void *b) {
    return str_cmp(((const FieldValues *)a)->key, ((const FieldValues *)b)->key);
}

static bool read_values(Rd *r, Object *o) {
    if (!open_value(r, '{')) return false;
    bool ok = true;
    Str name = {};
    Index *seen = index_new(r->a, 8);
    for (bool first = true; next_member(r, &first, &name, &ok);) {
        FieldValues f = {.key = str_dup(r->a, name)};
        if (!read_steps(r, &f.steps)) return false;
        size_t at = o->values.len;
        // The last of equal keys wins.
        if (index_put(seen, f.key, at))
            list_push(r->a, &o->values, f);
        else if (index_get(seen, f.key, &at))
            o->values.items[at] = f;
    }
    if (o->values.len > 1) qsort(o->values.items, o->values.len, sizeof(*o->values.items), by_key);
    return ok;
}

static bool read_role(Rd *r, Role *out) {
    Str name = {};
    if (!read_str(r, &name)) return false;
    for (size_t i = 0; i < COUNT_OF(ROLE_NAMES); i++) {
        if (str_eq(name, str_from(ROLE_NAMES[i]))) {
            *out = (Role)i;
            return true;
        }
    }
    return bad(r, "unknown variant `%.*s` of a role", STR_ARG(name));
}

static bool object_key(Rd *r, size_t i, void *out) {
    Object *o = out;
    switch (i) {
    case 0: return read_str(r, &o->name);
    case 1: return read_role(r, &o->role);
    case 2: return read_floats(r, &o->positions);
    case 3: return read_u32s(r, &o->triangles);
    case 4: return read_u32s(r, &o->strips);
    case 5: return read_values(r, o);
    default: return read_steps(r, &o->displacement);
    }
}

static bool read_range_list(Rd *r, FieldInfo *f) {
    if (!open_value(r, '[')) return false;
    bool ok = true;
    for (bool first = true; next_item(r, &first, &ok);) {
        Range range;
        if (!read_fixed(r, range.v, 2)) return false;
        list_push(r->a, &f->step_ranges, range);
    }
    return ok;
}

static bool field_key(Rd *r, size_t i, void *out) {
    FieldInfo *f = out;
    switch (i) {
    case 0: return read_str(r, &f->name);
    case 1: return read_str(r, &f->label);
    case 2: return read_str(r, &f->unit);
    case 3: return read_fixed(r, f->range.v, 2);
    default: return read_range_list(r, f);
    }
}

// A number in a shape's tree, with null as NaN.
static bool shape_number(Rd *r, const Json *v, double *out) {
    if (json_is(v, J_NULL))
        *out = NAN;
    else if (!json_f64(v, out))
        return bad(r, "a shape lacks a number");
    return true;
}

static bool read_shape(Rd *r, BodyShape *s) {
    Json v = {};
    if (!jp_value(&r->p, &v)) return false;
    Str type = json_str(json_get(&v, "type"));
    size_t kind = 0;
    while (kind < COUNT_OF(SHAPE_NAMES) && !str_eq(type, str_from(SHAPE_NAMES[kind]))) kind++;
    if (kind == COUNT_OF(SHAPE_NAMES)) return bad(r, "a shape has no known type");
    s->kind = (ShapeKind)kind;
    switch (s->kind) {
    case SHAPE_BOX: {
        const Json *size = json_get(&v, "size");
        if (!json_is(size, J_ARR) || json_len(size) != 3) return bad(r, "a box needs a size of 3 numbers");
        for (size_t i = 0; i < 3; i++)
            if (!shape_number(r, json_at(size, i), &s->size[i])) return false;
        return true;
    }
    case SHAPE_SPHERE: return shape_number(r, json_get(&v, "radius"), &s->radius);
    case SHAPE_CAPSULE:
    case SHAPE_CYLINDER:
        return shape_number(r, json_get(&v, "radius"), &s->radius) &&
               shape_number(r, json_get(&v, "length"), &s->length);
    case SHAPE_MESH: break;
    }
    uint64_t object;
    if (!json_u64(json_get(&v, "object"), &object) || object > SIZE_MAX) return bad(r, "a mesh shape lacks its object");
    s->object = (size_t)object;
    return true;
}

static bool body_key(Rd *r, size_t i, void *out) {
    Body *b = out;
    if (i == 0) return read_str(r, &b->name);
    if (i == 1) return read_shape(r, &b->shape);
    return read_floats(r, &b->poses);
}

static bool particle_key(Rd *r, size_t i, void *out) {
    ParticleSet *p = out;
    if (i == 0) return read_str(r, &p->name);
    if (i == 1) return read_f64(r, &p->radius);
    return read_steps(r, &p->positions);
}

static bool plot_key(Rd *r, size_t i, void *out) {
    Plot *s = out;
    switch (i) {
    case 0: return read_str(r, &s->name);
    case 1: return read_str(r, &s->x_label);
    case 2: return read_str(r, &s->y_label);
    case 3: return read_doubles(r, &s->x);
    case 4: return read_doubles(r, &s->y);
    case 5: return read_str(r, &s->x_unit);
    default: return read_str(r, &s->y_unit);
    }
}

#define READ_LIST(fn, type, names, required, read_key, ...)                                                            \
    static bool fn(Rd *r, void *out) {                                                                                 \
        LIST(type) *list = out;                                                                                        \
        if (!open_value(r, '[')) return false;                                                                         \
        bool ok = true;                                                                                                \
        for (bool first = true; next_item(r, &first, &ok);) {                                                          \
            type item = __VA_ARGS__;                                                                                   \
            if (!read_record(r, names, COUNT_OF(names), required, read_key, &item)) return false;                      \
            list_push(r->a, list, item);                                                                               \
        }                                                                                                              \
        return ok;                                                                                                     \
    }

static const char *const OBJECT_KEYS[] = {"name", "role", "positions", "triangles", "strips", "values", "displacement"};
static const char *const FIELD_KEYS[] = {"name", "label", "unit", "range", "step_ranges"};
static const char *const BODY_KEYS[] = {"name", "shape", "poses"};
static const char *const PARTICLE_KEYS[] = {"name", "radius", "positions"};
static const char *const PLOT_KEYS[] = {"name", "x_label", "y_label", "x", "y", "x_unit", "y_unit"};

READ_LIST(read_objects, Object, OBJECT_KEYS, COUNT_OF(OBJECT_KEYS), object_key, {})
READ_LIST(read_field_list, FieldInfo, FIELD_KEYS, COUNT_OF(FIELD_KEYS), field_key, {})
READ_LIST(read_bodies, Body, BODY_KEYS, COUNT_OF(BODY_KEYS), body_key, {})
READ_LIST(read_particles, ParticleSet, PARTICLE_KEYS, COUNT_OF(PARTICLE_KEYS), particle_key, {})
READ_LIST(read_plots, Plot, PLOT_KEYS, 5, plot_key, {.x_unit = S(""), .y_unit = S("")})

static bool read_bbox_key(Rd *r, size_t i, void *out) {
    Box3 *b = out;
    return read_fixed(r, i == 0 ? b->min.v : b->max.v, 3);
}

static bool read_notes(Rd *r, StrList *out) {
    if (!open_value(r, '[')) return false;
    bool ok = true;
    for (bool first = true; next_item(r, &first, &ok);) {
        Str note;
        if (!read_str(r, &note)) return false;
        list_push(r->a, out, note);
    }
    return ok;
}

static const char *const RESULT_KEYS[] = {"format", "version", "times",     "time_unit", "bbox", "objects",
                                          "fields", "bodies",  "particles", "series",    "notes"};

static bool result_key(Rd *r, size_t i, void *out) {
    static const char *const BOX_KEYS[] = {"min", "max"};
    SimResult *s = out;
    uint64_t version;
    switch (i) {
    case 0: return read_str(r, &s->format);
    case 1:
        if (!read_index(r, UINT32_MAX, &version)) return false;
        s->version = (uint32_t)version;
        return true;
    case 2: return read_doubles(r, &s->times);
    case 3: return read_str(r, &s->time_unit);
    case 4: return read_record(r, BOX_KEYS, 2, 2, read_bbox_key, &s->bbox);
    case 5: return read_objects(r, &s->objects);
    case 6: return read_field_list(r, &s->fields);
    case 7: return read_bodies(r, &s->bodies);
    case 8: return read_particles(r, &s->particles);
    case 9: return read_plots(r, &s->series);
    default: return read_notes(r, &s->notes);
    }
}

bool simres_read(Arena *a, Str json, SimResult *out, Err *err) {
    if (json.len >= UINT32_MAX) return fail(a, err, SIMRES_FORMAT, "JSON document too large");
    Arena *tmp = arena_new();
    Rd r = {.a = a};
    jp_init(&r.p, tmp, json);
    *out = (SimResult){};
    bool ok = read_record(&r, RESULT_KEYS, COUNT_OF(RESULT_KEYS), COUNT_OF(RESULT_KEYS), result_key, out);
    if (ok && jp_peek(&r.p) >= 0) ok = jp_fail_here(&r.p, "trailing characters");
    if (!ok) {
        size_t line, column;
        jp_position(&r.p, r.msg.len ? r.p.pos : r.p.error_at, &line, &column);
        Str what = r.msg.len ? r.msg : str_from(r.p.error);
        fail(a, err, SIMRES_FORMAT, "%.*s at line %zu column %zu", STR_ARG(what), line, column);
    }
    jp_free(&r.p);
    arena_free(tmp);
    return ok;
}
