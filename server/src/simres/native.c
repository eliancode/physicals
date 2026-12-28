// Inputs that are not meshes from a solver: the result format written directly as JSON (motion, particles and plots,
// from a script that drives MuJoCo, PyBullet, Genesis and the like), and CSV tables for plots. STL is in stl.c.
#include "simres/simres.h"

#include <math.h>

const char SIMRES_GUIDE[] =
    "Write a .json file: {\"format\": \"physical-sim-result\", \"version\": 1, \"times\": [t0, t1, ...], \"time_unit\": \"s\", \"bodies\": [{\"name\": \"lid\", \"shape\": SHAPE, \"poses\": [[x, y, z, qw, qx, qy, qz] per time]}], \"particles\": [{\"name\": \"foam\", \"radius\": r, \"positions\": [[x, y, z, x, y, z, ...] per time]}], \"series\": [{\"name\": \"force\", \"x_label\": \"displacement\", \"x_unit\": \"mm\", \"y_label\": \"force\", \"y_unit\": \"N\", \"x\": [...], \"y\": [...]}]}. SHAPE is {\"type\": \"box\", \"size\": [x, y, z]}, {\"type\": \"sphere\", \"radius\": r}, {\"type\": \"capsule\" or \"cylinder\", \"radius\": r, \"length\": l} along the body's z, or {\"type\": \"mesh\", \"path\": \"part.stl\"} next to the JSON in the body's frame. Z up, the model's units, full sizes (not half). bodies, particles and series are each optional. For a plot alone a .csv works too: the first column is x, every other column a series, units in brackets in the header (`displacement [mm],force [N]`).";

enum { MAX_BODIES = 256, MAX_PARTICLES = 500000, MAX_SERIES = 16, MAX_SERIES_POINTS = 200000 };

[[gnu::format(printf, 4, 5)]] static bool bad(Arena *a, Err *err, Str path, const char *fmt, ...) {
    va_list args;
    va_start(args, fmt);
    Str detail = str_vfmt(a, fmt, args);
    va_end(args);
    return fail(a, err, SIMRES_FORMAT, "`%.*s` could not be read: %.*s", STR_ARG(path), STR_ARG(detail));
}

static bool read_input(Arena *a, Str path, Str *out, Err *err) {
    if (file_read(a, path, SIZE_MAX, out, err)) return true;
    if (err) err->kind = SIMRES_IO;
    return false;
}

// ---- the JSON a script writes ---------------------------------------------------------------------------------------
// The result format with bodies, particles and series only, and mesh shapes given as STL files next to the JSON.
typedef struct ShapeInput {
    int kind; // ShapeKind
    union {
        double size[3];
        struct {
            double radius, length;
        } round;
        Str path;
    } u;
} ShapeInput;
typedef double Pose[7];
typedef struct BodyInput {
    Str name;
    ShapeInput shape;
    LIST(Pose) poses;
} BodyInput;
typedef struct ParticlesInput {
    Str name;
    double radius;
    LIST(F64List) positions;
} ParticlesInput;
typedef struct Input {
    Str format;
    uint32_t version;
    F64List times;
    Str time_unit;
    LIST(BodyInput) bodies;
    LIST(ParticlesInput) particles;
    LIST(Plot) series;
} Input;

#define LIST_OF(item_) {.kind = K_LIST, .size = sizeof(StrList), .item = &(item_)}
#define RUST_STRUCT(name_, ctype, fields_, deny)                                                                       \
    {.kind = K_STRUCT, .name = (name_), .size = sizeof(ctype), .fields = (fields_), .deny_unknown = (deny)}

static const Type T_F64S = LIST_OF(T_F64);
static const Type T_F64_LISTS = LIST_OF(T_F64S);
static const Type T_SIZE = TYPE_FIXED(T_F64, 3, sizeof(double));
static const Type T_POSE = TYPE_FIXED(T_F64, 7, sizeof(double));
static const Type T_POSES = LIST_OF(T_POSE);

// The offsets of a variant's fields are within the union.
static const Field BOX_FIELDS[] = {{"size", 0, &T_SIZE, 0}, FIELDS_END};
static const Field SPHERE_FIELDS[] = {{"radius", 0, &T_F64, 0}, FIELDS_END};
static const Field ROUND_FIELDS[] = {{"radius", 0, &T_F64, 0}, {"length", sizeof(double), &T_F64, 0}, FIELDS_END};
static const Field MESH_FIELDS[] = {{"path", 0, &T_STR, 0}, FIELDS_END};
static const Type T_BOX = RUST_STRUCT("Box", ShapeInput, BOX_FIELDS, true);
static const Type T_SPHERE = RUST_STRUCT("Sphere", ShapeInput, SPHERE_FIELDS, true);
static const Type T_ROUND = RUST_STRUCT("Round", ShapeInput, ROUND_FIELDS, true);
static const Type T_MESH = RUST_STRUCT("Mesh", ShapeInput, MESH_FIELDS, true);
static const Variant SHAPES[] = {{SHAPE_BOX, "box", &T_BOX},           {SHAPE_SPHERE, "sphere", &T_SPHERE},
                                 {SHAPE_CAPSULE, "capsule", &T_ROUND}, {SHAPE_CYLINDER, "cylinder", &T_ROUND},
                                 {SHAPE_MESH, "mesh", &T_MESH},        {0, nullptr, nullptr}};
static const Type T_SHAPE = {.kind = K_UNION,
                             .name = "ShapeInput",
                             .size = sizeof(ShapeInput),
                             .tag = "type",
                             .variants = SHAPES,
                             .union_offset = offsetof(ShapeInput, u)};

static const Field BODY_FIELDS[] = {FIELD(BodyInput, name, T_STR), FIELD(BodyInput, shape, T_SHAPE),
                                    FIELD(BodyInput, poses, T_POSES), FIELDS_END};
static const Field PARTICLES_FIELDS[] = {FIELD(ParticlesInput, name, T_STR), FIELD(ParticlesInput, radius, T_F64),
                                         FIELD(ParticlesInput, positions, T_F64_LISTS), FIELDS_END};
static const Field PLOT_FIELDS[] = {FIELD(Plot, name, T_STR),
                                    FIELD(Plot, x_label, T_STR),
                                    FIELD_F(Plot, x_unit, T_STR, F_DEFAULT),
                                    FIELD(Plot, y_label, T_STR),
                                    FIELD_F(Plot, y_unit, T_STR, F_DEFAULT),
                                    FIELD(Plot, x, T_F64S),
                                    FIELD(Plot, y, T_F64S),
                                    FIELDS_END};
static const Type T_BODY = RUST_STRUCT("BodyInput", BodyInput, BODY_FIELDS, true);
static const Type T_PARTICLES = RUST_STRUCT("ParticlesInput", ParticlesInput, PARTICLES_FIELDS, true);
static const Type T_PLOT = RUST_STRUCT("Series", Plot, PLOT_FIELDS, false);
static const Type T_BODIES = LIST_OF(T_BODY);
static const Type T_PARTICLE_SETS = LIST_OF(T_PARTICLES);
static const Type T_PLOTS = LIST_OF(T_PLOT);
static const Field INPUT_FIELDS[] = {FIELD(Input, format, T_STR),
                                     FIELD(Input, version, T_U32),
                                     FIELD_F(Input, times, T_F64S, F_DEFAULT),
                                     FIELD_F(Input, time_unit, T_OPT_STR, F_DEFAULT),
                                     FIELD_F(Input, bodies, T_BODIES, F_DEFAULT),
                                     FIELD_F(Input, particles, T_PARTICLE_SETS, F_DEFAULT),
                                     FIELD_F(Input, series, T_PLOTS, F_DEFAULT),
                                     FIELDS_END};
static const Type T_INPUT = RUST_STRUCT("Input", Input, INPUT_FIELDS, true);

// `rel` joined to `dir`, when `rel` is relative and never climbs out with "..".
static bool inside(Arena *a, Str dir, Str rel, Str *out) {
    if (rel.len && rel.ptr[0] == '/') return false;
    if (memchr(rel.ptr, 0, rel.len)) return false;
    Str rest = rel, part;
    while (str_next_split(&rest, '/', &part))
        if (str_eq(part, S(".."))) return false;
    *out = str_is_some(dir) && dir.len ? path_join(a, dir, rel) : rel;
    return true;
}

static bool mesh_shape(Arena *a, Str path, const BodyInput *b, SimResult *r, Err *err) {
    Str rel = b->shape.u.path, stl;
    if (!inside(a, path_dir(path), rel, &stl))
        return bad(a, err, path, "the mesh `%.*s` of body `%.*s` must be a relative path inside the JSON's folder",
                   STR_ARG(rel), STR_ARG(b->name));
    Object o = {};
    if (!simres_read_stl(a, stl, &o, err)) return false;
    o.name = str_dup(a, b->name);
    o.role = ROLE_BODY;
    list_push(a, &r->objects, o);
    return true;
}

static bool body_shape(Arena *a, Str path, const BodyInput *b, SimResult *r, BodyShape *out, Err *err) {
    const ShapeInput *in = &b->shape;
    double radius = in->u.round.radius, length = in->u.round.length;
    *out = (BodyShape){.kind = (ShapeKind)in->kind};
    bool sized = false;
    switch (out->kind) {
    case SHAPE_BOX:
        memcpy(out->size, in->u.size, sizeof(out->size));
        sized = out->size[0] > 0.0 && out->size[1] > 0.0 && out->size[2] > 0.0;
        break;
    case SHAPE_SPHERE:
        out->radius = radius;
        sized = radius > 0.0;
        break;
    case SHAPE_CAPSULE:
    case SHAPE_CYLINDER:
        out->radius = radius;
        out->length = length;
        sized = radius > 0.0 && (out->kind == SHAPE_CAPSULE ? length >= 0.0 : length > 0.0);
        break;
    case SHAPE_MESH:
        if (!mesh_shape(a, path, b, r, err)) return false;
        out->object = r->objects.len - 1;
        return true;
    }
    return sized || bad(a, err, path, "body `%.*s` has a shape with a size that is not positive", STR_ARG(b->name));
}

static bool add_body(Arena *a, Str path, const BodyInput *b, size_t steps, SimResult *r, Err *err) {
    if (b->poses.len != steps)
        return bad(a, err, path, "body `%.*s` has %zu poses for %zu times; give one pose per time", STR_ARG(b->name),
                   b->poses.len, steps);
    Body body = {.name = str_dup(a, b->name)};
    if (!body_shape(a, path, b, r, &body.shape, err)) return false;
    for (size_t i = 0; i < b->poses.len; i++) {
        const double *p = b->poses.items[i];
        double sum = 0.0;
        for (int k = 3; k < 7; k++) sum += p[k] * p[k];
        double n = sqrt(sum);
        bool finite = true;
        for (int k = 0; k < 7; k++) finite = finite && isfinite(p[k]);
        if (isnan(n) || n <= 1e-12 || !finite)
            return bad(
                a, err, path,
                "body `%.*s` pose %zu is not valid: the position must be finite and the quaternion (qw, qx, qy, qz) not zero",
                STR_ARG(b->name), i);
        for (int k = 0; k < 3; k++) list_push(a, &body.poses, (float)p[k]);
        for (int k = 3; k < 7; k++) list_push(a, &body.poses, (float)(p[k] / n));
    }
    list_push(a, &r->bodies, body);
    return true;
}

static bool add_particles(Arena *a, Str path, const ParticlesInput *p, size_t steps, SimResult *r, Err *err) {
    if (p->positions.len != steps)
        return bad(a, err, path, "particles `%.*s` have %zu steps of positions for %zu times", STR_ARG(p->name),
                   p->positions.len, steps);
    size_t count = p->positions.len ? p->positions.items[0].len : 0;
    bool even = count % 3 == 0;
    list_for(F64List, s, &p->positions) even = even && s->len == count;
    if (!even)
        return bad(a, err, path, "particles `%.*s` need the same number of x, y, z triples in every step",
                   STR_ARG(p->name));
    if (count / 3 > MAX_PARTICLES)
        return bad(a, err, path, "particles `%.*s` have %zu per step; at most %d", STR_ARG(p->name), count / 3,
                   MAX_PARTICLES);
    if (isnan(p->radius) || p->radius <= 0.0)
        return bad(a, err, path, "particles `%.*s` need a positive radius", STR_ARG(p->name));
    ParticleSet set = {.name = str_dup(a, p->name), .radius = p->radius};
    list_for(F64List, s, &p->positions) {
        F32List step = {.items = NEW_N(a, float, s->len), .len = s->len, .cap = s->len};
        for (size_t i = 0; i < s->len; i++) step.items[i] = (float)s->items[i];
        list_push(a, &set.positions, step);
    }
    list_push(a, &r->particles, set);
    return true;
}

static bool check_series(Arena *a, Str path, const Plot *series, size_t n, Err *err) {
    if (n > MAX_SERIES) return bad(a, err, path, "%zu series; at most %d", n, MAX_SERIES);
    for (size_t i = 0; i < n; i++) {
        const Plot *s = &series[i];
        if (s->x.len != s->y.len || s->x.len == 0 || s->x.len > MAX_SERIES_POINTS)
            return bad(a, err, path, "series `%.*s` needs as many x as y values, between 1 and %d (it has %zu and %zu)",
                       STR_ARG(s->name), MAX_SERIES_POINTS, s->x.len, s->y.len);
    }
    return true;
}

static bool from_input(Arena *a, Str path, const Input *in, SimResult *r, Err *err) {
    if (!str_eq(in->format, S(RESULT_FORMAT)) || in->version != RESULT_VERSION)
        return bad(a, err, path, "`format` must be \"%s\" and `version` %d", RESULT_FORMAT, RESULT_VERSION);
    simres_init(a, r);
    size_t steps = in->times.len ? in->times.len : 1;
    if (in->times.len) {
        list_for(double, t, &in->times) if (!isfinite(*t)) return bad(a, err, path,
                                                                      "`times` has a value that is not a number");
        r->times =
            (F64List){arena_copy(a, in->times.items, in->times.len * sizeof(double)), in->times.len, in->times.len};
    }
    if (str_is_some(in->time_unit)) r->time_unit = str_dup(a, in->time_unit);
    if (in->bodies.len > MAX_BODIES) return bad(a, err, path, "%zu bodies; at most %d", in->bodies.len, MAX_BODIES);
    list_for(BodyInput, b, &in->bodies) if (!add_body(a, path, b, steps, r, err)) return false;
    list_for(ParticlesInput, p, &in->particles) if (!add_particles(a, path, p, steps, r, err)) return false;
    if (!check_series(a, path, in->series.items, in->series.len, err)) return false;
    list_for(Plot, s, &in->series) {
        size_t bytes = s->x.len * sizeof(double);
        Plot plot = {.name = str_dup(a, s->name),
                     .x_label = str_dup(a, s->x_label),
                     .x_unit = str_is_some(s->x_unit) ? str_dup(a, s->x_unit) : S(""),
                     .y_label = str_dup(a, s->y_label),
                     .y_unit = str_is_some(s->y_unit) ? str_dup(a, s->y_unit) : S(""),
                     .x = {arena_copy(a, s->x.items, bytes), s->x.len, s->x.len},
                     .y = {arena_copy(a, s->y.items, bytes), s->y.len, s->y.len}};
        list_push(a, &r->series, plot);
    }
    if (!r->bodies.len && !r->particles.len && !r->series.len)
        return bad(a, err, path, "the result has no bodies, particles or series");
    simres_bbox(r);
    return true;
}

// `path`'s folder is where its mesh shapes are looked up.
bool simres_read_json(Arena *a, Str path, SimResult *out, Err *err) {
    // The text and what it parses to are only needed until the result is built, which copies what it keeps.
    Arena *tmp = arena_new();
    Str data;
    Input in = {};
    Err parse = {};
    bool ok = read_input(tmp, path, &data, err);
    if (!ok && err) err->msg = str_dup(a, err->msg);
    if (ok)
        ok = (type_parse(tmp, &T_INPUT, data, &in, &parse) || bad(a, err, path, "%.*s", STR_ARG(parse.msg))) &&
             from_input(a, path, &in, out, err);
    arena_free(tmp);
    return ok;
}

// ---- CSV ------------------------------------------------------------------------------------------------------------
// `force [N]` to ("force", "N"); `force` to ("force", "").
static void label_and_unit(Str cell, Str *label, Str *unit) {
    cell = str_trim(cell);
    while (cell.len && cell.ptr[0] == '"') cell = str_from_pos(cell, 1);
    while (cell.len && cell.ptr[cell.len - 1] == '"') cell.len--;
    ptrdiff_t open = str_find_char(cell, '['), close = str_rfind_char(cell, ']');
    if (open >= 0 && close >= 0 && open < close) {
        *label = str_trim(str_sub(cell, 0, (size_t)open));
        *unit = str_trim(str_sub(cell, (size_t)open + 1, (size_t)close));
    } else {
        *label = cell;
        *unit = S("");
    }
}

// The next line that holds something: trimmed, not empty and not a comment.
static bool next_row(Str *rest, Str *out) {
    Str line;
    while (str_next_line(rest, &line)) {
        line = str_trim(line);
        if (line.len && line.ptr[0] != '#') {
            *out = line;
            return true;
        }
    }
    return false;
}

static size_t occurrences(Str s, char c) {
    size_t n = 0;
    for (size_t i = 0; i < s.len; i++) n += s.ptr[i] == c;
    return n;
}

typedef struct Column {
    Str label, unit;
    F64List values;
} Column;

static bool read_table(Arena *a, Str path, Str text, SimResult *out, Err *err) {
    Str rest = text, header, line;
    if (!next_row(&rest, &header)) return bad(a, err, path, "the table is empty");
    // The most frequent separator; a tie goes to the later one.
    char sep = ',';
    const char seps[] = {';', '\t'};
    for (size_t i = 0; i < COUNT_OF(seps); i++)
        if (occurrences(header, seps[i]) >= occurrences(header, sep)) sep = seps[i];
    size_t names = occurrences(header, sep) + 1;
    if (names < 2) return bad(a, err, path, "the table needs an x column and at least one y column");
    if (names - 1 > MAX_SERIES) return bad(a, err, path, "%zu y columns; at most %d", names - 1, MAX_SERIES);

    Column columns[MAX_SERIES + 1] = {};
    Str cells = header, cell;
    for (size_t c = 0; c < names && str_next_split(&cells, sep, &cell); c++)
        label_and_unit(cell, &columns[c].label, &columns[c].unit);

    for (size_t row = 2; next_row(&rest, &line); row++) {
        size_t got = occurrences(line, sep) + 1;
        if (got != names) return bad(a, err, path, "row %zu has %zu cells, the header %zu", row, got, names);
        cells = line;
        for (size_t c = 0; c < names && str_next_split(&cells, sep, &cell); c++) {
            cell = str_trim(cell);
            double v;
            if (!str_to_f64(cell, &v))
                return bad(a, err, path, "row %zu has `%.*s`, which is not a number", row, STR_ARG(cell));
            list_push(a, &columns[c].values, v);
        }
    }

    simres_init(a, out);
    for (size_t c = 1; c < names; c++) {
        Plot plot = {.name = columns[c].label,
                     .x_label = columns[0].label,
                     .x_unit = columns[0].unit,
                     .y_label = columns[c].label,
                     .y_unit = columns[c].unit,
                     .x = columns[0].values,
                     .y = columns[c].values};
        list_push(a, &out->series, plot);
    }
    return check_series(a, path, out->series.items, out->series.len, err);
}

// The first column is x, every other column one series. Headers may carry a unit in brackets, such as `force [N]`.
// Lines starting with `#` are skipped; the separator is a comma, semicolon or tab.
bool simres_read_csv(Arena *a, Str path, SimResult *out, Err *err) {
    Str data;
    if (!read_input(a, path, &data, err)) return false;
    if (!utf8_valid(data))
        return fail(a, err, SIMRES_IO, "cannot read `%.*s`: stream did not contain valid UTF-8", STR_ARG(path));
    return read_table(a, path, data, out, err);
}
