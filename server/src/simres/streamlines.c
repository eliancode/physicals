// Streamlines: integration through the tetrahedra of a mesh, with the velocity interpolated linearly inside each one.
#include "base/os.h"
#include "simres/simres.h"

#include <math.h>

// Defined in cut.c.
int simres_cell_tets(const Dataset *d, size_t i, uint32_t out[6][4]);

// No tetrahedron (no hint).
#define NONE SIZE_MAX
// Barycentric coordinates below this count as outside. They are dimensionless, so this is relative.
#define INSIDE (-1e-9)
// Most entries of the grid. A mesh of huge, overlapping cells gets a coarser grid instead of all the memory there is.
#define MAX_GRID_ENTRIES ((size_t)1 << 28)

typedef struct V3 {
    double x, y, z;
} V3;

static V3 add(V3 a, V3 b) { return (V3){a.x + b.x, a.y + b.y, a.z + b.z}; }
static V3 sub(V3 a, V3 b) { return (V3){a.x - b.x, a.y - b.y, a.z - b.z}; }
static V3 scale(V3 a, double s) { return (V3){a.x * s, a.y * s, a.z * s}; }
static double dot(V3 a, V3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
static V3 cross(V3 a, V3 b) { return (V3){a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
static double norm(V3 a) { return sqrt(dot(a, a)); }
static V3 v3(P3 p) { return (V3){p.v[0], p.v[1], p.v[2]}; }

typedef struct Tet {
    uint32_t ids[4];
    V3 origin;   // the position of corner 0
    V3 rows[3];  // dotted with p - origin: the barycentric coordinates of corners 1 to 3
    double size; // the cube root of 6 times the volume: the local length that steps are measured in
} Tet;

// A point in the mesh: where it is, which tetrahedron holds it and its barycentric coordinates there.
typedef struct State {
    V3 x;
    size_t tet;
    double l[4];
} State;

typedef struct Grid {
    const P3 *points, *velocity;
    Tet *tets;
    size_t count;
    double lo[3], inv_cell[3];
    size_t dim;    // grid cells per axis
    size_t *start; // grid cell c lists items[start[c] .. start[c + 1]], indices into tets
    uint32_t *items;
} Grid;

// Whether root^3 is less than (-1), equal to or more than (1) cube * 2^108, exactly: 165 bits, more than any type every
// compiler has.
static int cube_compare(uint64_t root, uint64_t cube) {
    typedef unsigned __int128 Wide;
    Wide square = (Wide)root * root, low = (Wide)root * (uint64_t)square;
    Wide high = (Wide)root * (uint64_t)(square >> 64) + (low >> 64), want = (Wide)cube << 44;
    return high != want ? (high < want ? -1 : 1) : (uint64_t)low != 0;
}

// The cube root, correctly rounded. Rust links its own, which is; glibc's can be one bit off, and that shows in every
// streamline, since steps are measured in it.
static double cube_root(double v) {
    if (v == 0.0 || !isfinite(v)) return v;
    int e;
    double m = frexp(fabs(v), &e); // [0.5, 1)
    int rest = ((e % 3) + 3) % 3;
    m = ldexp(m, rest); // [0.5, 4), so the root is in [0.79, 1.59)
    // Roots and the points halfway between them are whole numbers of 2^-54; their cubes are compared exactly.
    uint64_t cube = (uint64_t)ldexp(m, 54);
    double y = cbrt(m);
    for (;;) {
        double below = nextafter(y, 0.0), above = nextafter(y, 2.0);
        uint64_t at = (uint64_t)ldexp(y, 54);
        if (cube_compare((at + (uint64_t)ldexp(above, 54)) / 2, cube) < 0)
            y = above;
        else if (cube_compare((at + (uint64_t)ldexp(below, 54)) / 2, cube) > 0)
            y = below;
        else
            break;
    }
    return copysign(ldexp(y, (e - rest) / 3), v);
}

// The tetrahedron over ids; false when it is flat (no volume) and so cannot hold a point.
static bool tet_new(const P3 *points, const uint32_t ids[4], Tet *out) {
    V3 p0 = v3(points[ids[0]]);
    V3 e1 = sub(v3(points[ids[1]]), p0), e2 = sub(v3(points[ids[2]]), p0), e3 = sub(v3(points[ids[3]]), p0);
    V3 c23 = cross(e2, e3), c31 = cross(e3, e1), c12 = cross(e1, e2);
    double det = dot(e1, c23);
    if (det == 0.0 || !isfinite(det)) return false;
    double inv = 1.0 / det;
    *out =
        (Tet){.origin = p0, .rows = {scale(c23, inv), scale(c31, inv), scale(c12, inv)}, .size = cube_root(fabs(det))};
    memcpy(out->ids, ids, sizeof(out->ids));
    return true;
}

static bool barycentric(const Tet *t, V3 p, double l[4]) {
    V3 w = sub(p, t->origin);
    double l1 = dot(t->rows[0], w), l2 = dot(t->rows[1], w), l3 = dot(t->rows[2], w);
    l[0] = 1.0 - l1 - l2 - l3;
    l[1] = l1;
    l[2] = l2;
    l[3] = l3;
    return l[0] >= INSIDE && l1 >= INSIDE && l2 >= INSIDE && l3 >= INSIDE;
}

// The grid cell containing a coordinate on axis k, clamped to the grid.
static size_t cell_of(const Grid *f, double p, int k) {
    double c = floor((p - f->lo[k]) * f->inv_cell[k]);
    if (!(c > 0.0)) return 0;
    return c >= (double)(f->dim - 1) ? f->dim - 1 : (size_t)c;
}

// The first and last grid cell per axis that the bounding box of a tetrahedron overlaps.
static void cell_range(const Grid *f, const Tet *t, size_t a[3], size_t b[3]) {
    for (int k = 0; k < 3; k++) {
        double lo = INFINITY, hi = -INFINITY;
        for (int i = 0; i < 4; i++) {
            double v = f->points[t->ids[i]].v[k];
            lo = fmin(lo, v);
            hi = fmax(hi, v);
        }
        a[k] = cell_of(f, lo, k);
        b[k] = cell_of(f, hi, k);
    }
}

static void set_grid(Grid *f, const double lo[3], const double hi[3], size_t n) {
    f->dim = n;
    for (int k = 0; k < 3; k++) {
        double extent = hi[k] - lo[k];
        if (isnan(extent) || extent <= 0.0) extent = 1.0;
        f->lo[k] = lo[k];
        f->inv_cell[k] = (double)n / extent;
    }
}

static size_t grid_entries(const Grid *f) {
    size_t total = 0;
    for (size_t t = 0; t < f->count && total <= MAX_GRID_ENTRIES; t++) {
        size_t a[3], b[3];
        cell_range(f, &f->tets[t], a, b);
        total += (b[0] - a[0] + 1) * (b[1] - a[1] + 1) * (b[2] - a[2] + 1);
    }
    return total;
}

static void field_new(const Dataset *d, const P3 *velocity, Grid *f) {
    *f = (Grid){.points = d->points.items, .velocity = velocity};
    size_t cells = dataset_cells(d), capacity = 0;
    uint32_t tets[6][4];
    for (size_t i = 0; i < cells; i++) capacity += (size_t)simres_cell_tets(d, i, tets);
    f->tets = xmalloc(capacity * sizeof(*f->tets));
    for (size_t i = 0; i < cells; i++) {
        int n = simres_cell_tets(d, i, tets);
        for (int t = 0; t < n; t++)
            if (tet_new(f->points, tets[t], &f->tets[f->count])) f->count++;
    }

    double lo[3] = {INFINITY, INFINITY, INFINITY}, hi[3] = {-INFINITY, -INFINITY, -INFINITY};
    for (size_t i = 0; i < d->points.len; i++) {
        for (int k = 0; k < 3; k++) {
            lo[k] = fmin(lo[k], f->points[i].v[k]);
            hi[k] = fmax(hi[k], f->points[i].v[k]);
        }
    }
    double side = ceil(cbrt((double)MAX(f->count, 1)));
    size_t n = side > 128.0 ? 128 : side < 1.0 ? 1 : (size_t)side;
    set_grid(f, lo, hi, n);
    while (n > 1 && grid_entries(f) > MAX_GRID_ENTRIES) set_grid(f, lo, hi, n /= 2);

    // Two passes over the tetrahedra: count the entries per grid cell, then fill them in.
    size_t grid = n * n * n;
    f->start = xmalloc((grid + 1) * sizeof(*f->start));
    for (size_t t = 0; t < f->count; t++) {
        size_t a[3], b[3];
        cell_range(f, &f->tets[t], a, b);
        for (size_t z = a[2]; z <= b[2]; z++)
            for (size_t y = a[1]; y <= b[1]; y++)
                for (size_t x = a[0]; x <= b[0]; x++) f->start[x + n * (y + n * z) + 1]++;
    }
    for (size_t c = 1; c <= grid; c++) f->start[c] += f->start[c - 1];
    f->items = xmalloc(f->start[grid] * sizeof(*f->items));
    size_t *fill = xmalloc(grid * sizeof(*fill));
    memcpy(fill, f->start, grid * sizeof(*fill));
    for (size_t t = 0; t < f->count; t++) {
        size_t a[3], b[3];
        cell_range(f, &f->tets[t], a, b);
        for (size_t z = a[2]; z <= b[2]; z++)
            for (size_t y = a[1]; y <= b[1]; y++)
                for (size_t x = a[0]; x <= b[0]; x++) f->items[fill[x + n * (y + n * z)]++] = (uint32_t)t;
    }
    free(fill);
}

static void field_free(Grid *f) {
    free(f->tets);
    free(f->start);
    free(f->items);
}

// The state at p; false when p is outside the mesh. `hint` is the tetrahedron of the last point found, tried first.
static bool locate(const Grid *f, V3 p, size_t *hint, State *out) {
    out->x = p;
    if (*hint < f->count && barycentric(&f->tets[*hint], p, out->l)) {
        out->tet = *hint;
        return true;
    }
    size_t n = f->dim;
    size_t flat = cell_of(f, p.x, 0) + n * (cell_of(f, p.y, 1) + n * cell_of(f, p.z, 2));
    for (size_t i = f->start[flat]; i < f->start[flat + 1]; i++) {
        uint32_t t = f->items[i];
        if (barycentric(&f->tets[t], p, out->l)) {
            *hint = out->tet = t;
            return true;
        }
    }
    return false;
}

// The unit direction of the flow at a state, times sign; false where the flow is too slow to have one.
static bool direction(const Grid *f, const State *s, double sign, double floor_speed, V3 *out) {
    V3 v = {0.0, 0.0, 0.0};
    for (int i = 0; i < 4; i++) v = add(v, scale(v3(f->velocity[f->tets[s->tet].ids[i]]), s->l[i]));
    double n = norm(v);
    if (isnan(n) || n <= floor_speed) return false;
    *out = scale(v, sign / n);
    return true;
}

// Follows the flow from start (sign 1) or against it (sign -1) by RK4 steps of arc length. The trace ends when it
// leaves the mesh, the flow becomes too slow or the step stops moving. `out` gets the states, starting with `start`.
static void trace(const Grid *f, State start, double sign, const StreamOptions *o, double floor_speed, Buf *out) {
    out->len = 0;
    buf_add(out, &start, sizeof(start));
    size_t hint = start.tet;
    State cur = start, s2, s3, s4, next;
    for (size_t step = 0; step < o->max_steps; step++) {
        double h = o->step_fraction * f->tets[cur.tet].size;
        V3 k1, k2, k3, k4;
        if (!direction(f, &cur, sign, floor_speed, &k1)) break;
        if (!locate(f, add(cur.x, scale(k1, 0.5 * h)), &hint, &s2)) break;
        if (!direction(f, &s2, sign, floor_speed, &k2)) break;
        if (!locate(f, add(cur.x, scale(k2, 0.5 * h)), &hint, &s3)) break;
        if (!direction(f, &s3, sign, floor_speed, &k3)) break;
        if (!locate(f, add(cur.x, scale(k3, h)), &hint, &s4)) break;
        if (!direction(f, &s4, sign, floor_speed, &k4)) break;
        V3 slope = add(add(k1, scale(k2, 2.0)), add(scale(k3, 2.0), k4));
        if (!locate(f, add(cur.x, scale(slope, h / 6.0)), &hint, &next)) break;
        if (norm(sub(next.x, cur.x)) <= 1e-12 * h) break;
        buf_add(out, &next, sizeof(next));
        cur = next;
    }
}

static Streamline make_line(Arena *a, const Grid *f, const State *back, size_t nb, const State *fwd, size_t nf) {
    // Upstream first (read backwards), then downstream without the seed, which the upstream trace already has.
    size_t skip = nb ? 1 : 0, n = nb + nf - skip;
    Streamline line = {};
    line.points = (P3List){NEW_N(a, P3, n), n, n};
    line.weights.items = arena_array(a, n, sizeof(*line.weights.items));
    line.weights.len = line.weights.cap = n;
    Weight *weights = NEW_N(a, Weight, n * 4);
    for (size_t i = 0; i < n; i++) {
        const State *s = i < nb ? &back[nb - 1 - i] : &fwd[i - nb + skip];
        line.points.items[i] = (P3){{s->x.x, s->x.y, s->x.z}};
        for (int k = 0; k < 4; k++) weights[i * 4 + k] = (Weight){f->tets[s->tet].ids[k], s->l[k]};
        line.weights.items[i] = (WeightList){weights + i * 4, 4, 4};
    }
    return line;
}

void streamlines(Arena *a, const Dataset *d, const P3List *velocity, const StreamOptions *o, StreamlineList *out) {
    *out = (StreamlineList){};
    if (velocity->len != d->points.len || d->points.len == 0) return;
    double vmax = 0.0;
    for (size_t i = 0; i < velocity->len; i++) vmax = fmax(vmax, norm(v3(velocity->items[i])));
    if (vmax <= 0.0 || !isfinite(vmax)) return;
    Grid f;
    field_new(d, velocity->items, &f);
    // Below this speed the direction is undefined, so the trace stops.
    double floor_speed = 1e-9 * vmax;
    Buf forward = {}, backward = {};
    for (size_t i = 0; i < o->seeds.len; i++) {
        size_t hint = NONE;
        State start;
        if (!locate(&f, v3(o->seeds.items[i]), &hint, &start)) continue;
        trace(&f, start, 1.0, o, floor_speed, &forward);
        backward.len = 0;
        if (o->both_directions) trace(&f, start, -1.0, o, floor_speed, &backward);
        size_t nf = forward.len / sizeof(State), nb = backward.len / sizeof(State);
        if (nb + nf - (nb ? 1 : 0) < 2) continue;
        list_push(a, out, make_line(a, &f, (const State *)backward.ptr, nb, (const State *)forward.ptr, nf));
    }
    buf_free(&forward);
    buf_free(&backward);
    field_free(&f);
}

void seeds_on_line(Arena *a, P3 from, P3 to, size_t n, P3List *out) {
    *out = (P3List){NEW_N(a, P3, n), n, n};
    for (size_t i = 0; i < n; i++) {
        for (int k = 0; k < 3; k++) {
            out->items[i].v[k] = n == 1 ? (from.v[k] + to.v[k]) * 0.5
                                        : from.v[k] + (to.v[k] - from.v[k]) * ((double)i / (double)(n - 1));
        }
    }
}
