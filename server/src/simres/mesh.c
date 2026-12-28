// Mesh operations: the outer surface of a volume mesh, the line cells, averaging cell values to points, and turning
// vectors and tensors into the scalar the card colours by.
#include "base/hash.h"
#include "base/os.h"
#include "simres/simres.h"

#include <math.h>

// The faces of each solid, each listed so its normal points out (local corner numbers). -1 ends a triangle face.
typedef struct SolidFaces {
    int corners, faces;
    int8_t face[6][4];
} SolidFaces;
static const SolidFaces TETRA_FACES = {4, 4, {{0, 2, 1, -1}, {0, 1, 3, -1}, {1, 2, 3, -1}, {2, 0, 3, -1}}};
static const SolidFaces HEX_FACES = {
    8, 6, {{0, 3, 2, 1}, {4, 5, 6, 7}, {0, 1, 5, 4}, {1, 2, 6, 5}, {2, 3, 7, 6}, {3, 0, 4, 7}}};
// The bottom triangle of a wedge is 0, 1, 2 counter-clockwise seen from above, with 3, 4, 5 above it.
static const SolidFaces WEDGE_FACES = {6, 5, {{0, 2, 1, -1}, {3, 4, 5, -1}, {0, 1, 4, 3}, {1, 2, 5, 4}, {2, 0, 3, 5}}};
// The base of a pyramid is 0 to 3, the apex 4.
static const SolidFaces PYRAMID_FACES = {
    5, 5, {{0, 3, 2, 1}, {0, 1, 4, -1}, {1, 2, 4, -1}, {2, 3, 4, -1}, {3, 0, 4, -1}}};

static const SolidFaces *solid_faces(uint8_t kind) {
    switch (kind) {
    case CELL_TETRA:
    case CELL_QUADRATIC_TETRA: return &TETRA_FACES;
    case CELL_VOXEL:
    case CELL_HEXAHEDRON:
    case CELL_QUADRATIC_HEXAHEDRON:
    case CELL_TRIQUADRATIC_HEXAHEDRON: return &HEX_FACES;
    case CELL_WEDGE:
    case CELL_QUADRATIC_WEDGE: return &WEDGE_FACES;
    case CELL_PYRAMID:
    case CELL_QUADRATIC_PYRAMID: return &PYRAMID_FACES;
    default: return nullptr;
    }
}

static const Polyhedron *find_polyhedron(const Dataset *d, size_t cell) {
    size_t lo = 0, hi = d->polyhedra.len;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (d->polyhedra.items[mid].cell < cell)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo < d->polyhedra.len && d->polyhedra.items[lo].cell == cell ? &d->polyhedra.items[lo] : nullptr;
}

typedef void FaceFn(void *ctx, const uint32_t *ids, size_t n, uint32_t cell);

// Calls fn with each face of the 3D cell i. A polyhedron gives the faces it has, which may face either way.
static void for_each_solid_face(const Dataset *d, size_t i, FaceFn *fn, void *ctx) {
    uint8_t kind = d->cell_types.items[i];
    if (kind == CELL_POLYHEDRON) {
        const Polyhedron *p = find_polyhedron(d, i);
        if (!p) return;
        list_for(U32List, face, &p->faces) fn(ctx, face->items, face->len, (uint32_t)i);
        return;
    }
    const SolidFaces *table = solid_faces(kind);
    if (!table) return;
    size_t count;
    const uint32_t *c = dataset_cell(d, i, &count);
    if (count < (size_t)table->corners) return;
    uint32_t v[8] = {};
    memcpy(v, c, (size_t)table->corners * sizeof(*v));
    if (kind == CELL_VOXEL) { // VTK numbers a voxel's corners in a different order from the hexahedron's
        uint32_t t = v[2];
        v[2] = v[3];
        v[3] = t;
        t = v[6];
        v[6] = v[7];
        v[7] = t;
    }
    for (int f = 0; f < table->faces; f++) {
        uint32_t ids[4];
        size_t n = 0;
        while (n < 4 && table->face[f][n] >= 0) {
            ids[n] = v[table->face[f][n]];
            n++;
        }
        fn(ctx, ids, n, (uint32_t)i);
    }
}

// ---- how many 3D cells have each face -------------------------------------------------------------------------------

// A face's key is its corner ids sorted. Faces of up to four corners are padded with UINT32_MAX, which no point id can
// be; larger polygons are kept in a second table that points into a pool of ids.
typedef struct SmallFace {
    uint32_t key[4];
    uint32_t count;
} SmallFace;
typedef struct LargeFace {
    size_t start, len;
    uint64_t hash;
    uint32_t count;
} LargeFace;
typedef struct FaceTable {
    SmallFace *small;
    size_t small_mask;
    LargeFace *large;
    size_t large_mask;
    uint32_t *pool, *scratch;
    size_t pool_len, scratch_cap;
    uint64_t seed; // so that a file cannot be made to collide
} FaceTable;

static uint64_t mix(uint64_t x) {
    x ^= x >> 30;
    x *= 0xbf58476d1ce4e5b9u;
    x ^= x >> 27;
    x *= 0x94d049bb133111ebu;
    return x ^ (x >> 31);
}

static int cmp_u32(const void *a, const void *b) {
    uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    return (x > y) - (x < y);
}

static void small_key(const uint32_t *ids, size_t n, uint32_t k[4]) {
    for (size_t i = 0; i < 4; i++) k[i] = i < n ? ids[i] : UINT32_MAX;
#define ORDER(a, b)                                                                                                    \
    do {                                                                                                               \
        uint32_t lo_ = MIN(k[a], k[b]), hi_ = MAX(k[a], k[b]);                                                         \
        k[a] = lo_;                                                                                                    \
        k[b] = hi_;                                                                                                    \
    } while (0)
    ORDER(0, 1);
    ORDER(2, 3);
    ORDER(0, 2);
    ORDER(1, 3);
    ORDER(1, 2);
#undef ORDER
}

// A slot with count 0 is empty.
static SmallFace *small_slot(const FaceTable *t, const uint32_t k[4]) {
    uint64_t h = mix(mix(t->seed ^ ((uint64_t)k[0] << 32 | k[1])) ^ ((uint64_t)k[2] << 32 | k[3]));
    for (size_t at = h & t->small_mask;; at = (at + 1) & t->small_mask) {
        SmallFace *s = &t->small[at];
        if (s->count == 0 || memcmp(s->key, k, sizeof(s->key)) == 0) return s;
    }
}

// Sorts ids into the scratch space and finds the slot for them. `hash` gets the key's hash.
static LargeFace *large_slot(FaceTable *t, const uint32_t *ids, size_t n, uint64_t *hash) {
    if (n > t->scratch_cap) {
        t->scratch_cap = n * 2;
        t->scratch = xrealloc(t->scratch, t->scratch_cap * sizeof(*t->scratch));
    }
    memcpy(t->scratch, ids, n * sizeof(*ids));
    qsort(t->scratch, n, sizeof(*t->scratch), cmp_u32);
    *hash = xxh64(t->scratch, n * sizeof(*ids), t->seed);
    for (size_t at = *hash & t->large_mask;; at = (at + 1) & t->large_mask) {
        LargeFace *s = &t->large[at];
        if (s->count == 0 ||
            (s->hash == *hash && s->len == n && memcmp(t->pool + s->start, t->scratch, n * sizeof(*ids)) == 0))
            return s;
    }
}

static uint32_t face_count(FaceTable *t, const uint32_t *ids, size_t n) {
    if (n <= 4) {
        if (!t->small) return 0;
        uint32_t k[4];
        small_key(ids, n, k);
        return small_slot(t, k)->count;
    }
    if (!t->large) return 0;
    uint64_t hash;
    return large_slot(t, ids, n, &hash)->count;
}

static void face_add(void *ctx, const uint32_t *ids, size_t n, uint32_t cell) {
    FaceTable *t = ctx;
    if (n <= 4) {
        uint32_t k[4];
        small_key(ids, n, k);
        SmallFace *s = small_slot(t, k);
        if (s->count == 0) memcpy(s->key, k, sizeof(k));
        if (s->count < UINT32_MAX) s->count++;
        return;
    }
    uint64_t hash;
    LargeFace *s = large_slot(t, ids, n, &hash);
    if (s->count == 0) {
        *s = (LargeFace){t->pool_len, n, hash, 0};
        memcpy(t->pool + t->pool_len, t->scratch, n * sizeof(*ids));
        t->pool_len += n;
    }
    if (s->count < UINT32_MAX) s->count++;
}

typedef struct FaceTotals {
    size_t small, large, large_ids;
} FaceTotals;

static void face_total(void *ctx, const uint32_t *ids, size_t n, uint32_t cell) {
    FaceTotals *t = ctx;
    if (n <= 4) {
        t->small++;
    } else {
        t->large++;
        t->large_ids += n;
    }
}

// A power of two that leaves at least a fifth of the slots empty.
static size_t table_size(size_t entries) {
    size_t n = 16;
    while (n < entries + entries / 4) n *= 2;
    return n;
}

// ---- the outer surface ----------------------------------------------------------------------------------------------

typedef struct Out {
    Buf triangles, cells;
    FaceTable faces;
} Out;

// Adds one triangle, unless it repeats a point id.
static void push_triangle(Out *out, uint32_t a, uint32_t b, uint32_t c, uint32_t cell) {
    if (a == b || b == c || a == c) return;
    Tri t = {{a, b, c}};
    buf_add(&out->triangles, &t, sizeof(t));
    buf_add(&out->cells, &cell, sizeof(cell));
}

static void push_fan(Out *out, const uint32_t *ids, size_t n, uint32_t cell) {
    for (size_t k = 1; k + 1 < n; k++) push_triangle(out, ids[0], ids[k], ids[k + 1], cell);
}

static void solid_face_out(void *ctx, const uint32_t *ids, size_t n, uint32_t cell) {
    Out *out = ctx;
    if (face_count(&out->faces, ids, n) == 1) push_fan(out, ids, n, cell);
}

// Adds a 2D cell, unless a 3D cell has the same face. A triangle strip is checked triangle by triangle.
static void push_face_cell(const Dataset *d, size_t i, Out *out) {
    uint8_t kind = d->cell_types.items[i];
    size_t count;
    const uint32_t *c = dataset_cell(d, i, &count);
    uint32_t id = (uint32_t)i;
    if (kind == CELL_TRIANGLE_STRIP) {
        for (size_t k = 0; k + 2 < count; k++) {
            uint32_t t[3] = {c[k], c[k + 1], c[k + 2]};
            if (k % 2) {
                t[0] = c[k + 1];
                t[1] = c[k];
            }
            if (face_count(&out->faces, t, 3) == 0) push_triangle(out, t[0], t[1], t[2], id);
        }
        return;
    }
    uint32_t pixel[4];
    const uint32_t *ids = nullptr;
    size_t n = 0;
    switch (kind) {
    case CELL_TRIANGLE:
    case CELL_QUADRATIC_TRIANGLE:
        if (count >= 3) ids = c, n = 3;
        break;
    case CELL_QUAD:
    case CELL_QUADRATIC_QUAD:
    case CELL_BIQUADRATIC_QUAD:
        if (count >= 4) ids = c, n = 4;
        break;
    case CELL_PIXEL: // numbered like a quad, except that the last two corners are swapped
        if (count >= 4) {
            pixel[0] = c[0];
            pixel[1] = c[1];
            pixel[2] = c[3];
            pixel[3] = c[2];
            ids = pixel, n = 4;
        }
        break;
    case CELL_POLYGON: ids = c, n = count; break;
    default: break;
    }
    if (!ids || face_count(&out->faces, ids, n) != 0) return;
    push_fan(out, ids, n, id);
}

void boundary_surface(Arena *a, const Dataset *d, Surface *out) {
    size_t cells = dataset_cells(d);
    FaceTotals totals = {};
    for (size_t i = 0; i < cells; i++)
        if (cell_dimension(d->cell_types.items[i]) == 3) for_each_solid_face(d, i, face_total, &totals);

    Out o = {};
    FaceTable *t = &o.faces;
    random_bytes(&t->seed, sizeof(t->seed));
    if (totals.small) {
        size_t n = table_size(totals.small);
        t->small = xmalloc(n * sizeof(*t->small));
        t->small_mask = n - 1;
    }
    if (totals.large) {
        size_t n = table_size(totals.large);
        t->large = xmalloc(n * sizeof(*t->large));
        t->large_mask = n - 1;
        t->pool = xmalloc(totals.large_ids * sizeof(*t->pool));
    }
    for (size_t i = 0; i < cells; i++)
        if (cell_dimension(d->cell_types.items[i]) == 3) for_each_solid_face(d, i, face_add, t);

    for (size_t i = 0; i < cells; i++) {
        int dim = cell_dimension(d->cell_types.items[i]);
        if (dim == 3)
            for_each_solid_face(d, i, solid_face_out, &o);
        else if (dim == 2)
            push_face_cell(d, i, &o);
    }

    size_t n = o.triangles.len / sizeof(Tri);
    *out = (Surface){};
    out->triangles.items = arena_copy(a, o.triangles.ptr, o.triangles.len);
    out->triangles.len = out->triangles.cap = n;
    out->cells.items = arena_copy(a, o.cells.ptr, o.cells.len);
    out->cells.len = out->cells.cap = n;
    buf_free(&o.triangles);
    buf_free(&o.cells);
    free(t->small);
    free(t->large);
    free(t->pool);
    free(t->scratch);
}

// ---- line cells -----------------------------------------------------------------------------------------------------

typedef struct Line {
    const uint32_t *ids;
    size_t len;
} Line;
typedef struct Ends {
    uint32_t line[2];
    uint8_t count;
} Ends; // count stops at 3

static void add_end(Ends *e, size_t line) {
    if (e->count < 2) e->line[e->count] = (uint32_t)line;
    if (e->count < 3) e->count++;
}

// The unused line that continues at p, if exactly two line ends meet there; SIZE_MAX when there is none.
static size_t partner(const Ends *ends, const bool *used, uint32_t p) {
    const Ends *e = &ends[p];
    if (e->count != 2) return SIZE_MAX;
    if (!used[e->line[0]]) return e->line[0];
    if (!used[e->line[1]]) return e->line[1];
    return SIZE_MAX;
}

// Appends the line without its first point, reading it from its end p. Returns the last point appended.
static uint32_t extend(Buf *chain, Line l, uint32_t p) {
    bool forward = l.ids[0] == p;
    uint32_t last = p;
    for (size_t k = 1; k < l.len; k++) {
        last = l.ids[forward ? k : l.len - 1 - k];
        buf_add(chain, &last, sizeof(last));
    }
    return last;
}

void line_strips(Arena *a, const Dataset *d, U32Lists *out) {
    *out = (U32Lists){};
    size_t cells = dataset_cells(d);
    Buf found = {};
    for (size_t i = 0; i < cells; i++) {
        uint8_t kind = d->cell_types.items[i];
        Line l;
        l.ids = dataset_cell(d, i, &l.len);
        if (l.len < 2) continue;
        if (kind == CELL_LINE || kind == CELL_QUADRATIC_EDGE)
            l.len = 2;
        else if (kind != CELL_POLY_LINE)
            continue;
        buf_add(&found, &l, sizeof(l));
    }
    size_t count = found.len / sizeof(Line);
    if (!count) {
        buf_free(&found);
        return;
    }
    const Line *lines = (const Line *)found.ptr;
    Ends *ends = xmalloc(d->points.len * sizeof(*ends));
    bool *used = xmalloc(count * sizeof(*used));
    for (size_t i = 0; i < count; i++) {
        add_end(&ends[lines[i].ids[0]], i);
        add_end(&ends[lines[i].ids[lines[i].len - 1]], i);
    }

    // Lines are taken in order. A chain is what was put in front (kept back to front) and the rest.
    Buf front = {}, back = {};
    for (size_t i = 0; i < count; i++) {
        if (used[i]) continue;
        used[i] = true;
        front.len = back.len = 0;
        buf_add(&back, lines[i].ids, lines[i].len * sizeof(uint32_t));
        uint32_t tail = lines[i].ids[lines[i].len - 1], head = lines[i].ids[0];
        for (size_t j; (j = partner(ends, used, tail)) != SIZE_MAX;) {
            used[j] = true;
            tail = extend(&back, lines[j], tail);
        }
        for (size_t j; (j = partner(ends, used, head)) != SIZE_MAX;) {
            used[j] = true;
            head = extend(&front, lines[j], head);
        }
        size_t nf = front.len / sizeof(uint32_t), nb = back.len / sizeof(uint32_t);
        U32List strip = {NEW_N(a, uint32_t, nf + nb), nf + nb, nf + nb};
        for (size_t k = 0; k < nf; k++) strip.items[k] = ((const uint32_t *)front.ptr)[nf - 1 - k];
        memcpy(strip.items + nf, back.ptr, back.len);
        list_push(a, out, strip);
    }
    buf_free(&front);
    buf_free(&back);
    buf_free(&found);
    free(ends);
    free(used);
}

// ---- values ---------------------------------------------------------------------------------------------------------

// Above this many numbers the result has a name and components but no values, so that a file with an absurd number of
// components cannot end the process. No mesh the server can read comes near it.
#define MAX_POINT_VALUES ((size_t)1 << 30)

static size_t tuples(const Array *in) { return in->components ? in->values.len / in->components : 0; }

void cell_to_point(Arena *a, const Dataset *d, const Array *in, Array *out) {
    size_t comp = in->components, np = d->points.len, total;
    *out = (Array){.name = str_dup(a, in->name), .components = comp};
    if (__builtin_mul_overflow(np, comp, &total) || total > MAX_POINT_VALUES) return;
    double *sum = NEW_N(a, double, total);
    uint32_t *count = xmalloc(total * sizeof(*count));
    size_t cells = MIN(dataset_cells(d), tuples(in));
    for (size_t i = 0; i < cells; i++) {
        const double *vals = in->values.items + i * comp;
        size_t n;
        const uint32_t *c = dataset_cell(d, i, &n);
        for (size_t j = 0; j < n; j++) {
            size_t base = (size_t)c[j] * comp;
            for (size_t k = 0; k < comp; k++) {
                if (isnan(vals[k])) continue;
                sum[base + k] += vals[k];
                count[base + k]++;
            }
        }
    }
    for (size_t i = 0; i < total; i++) sum[i] = count[i] ? sum[i] / (double)count[i] : (double)NAN;
    free(count);
    out->values = (F64List){sum, total, total};
}

void principal_stresses(const double s[6], double *max, double *min) {
    for (int i = 0; i < 6; i++) {
        if (isnan(s[i])) {
            *max = *min = NAN;
            return;
        }
    }
    double xx = s[0], yy = s[1], zz = s[2], xy = s[3], yz = s[4], xz = s[5];
    double q = (xx + yy + zz) / 3.0;
    double p1 = xy * xy + xz * xz + yz * yz;
    if (p1 == 0.0) { // diagonal: the eigenvalues are the diagonal entries
        *max = fmax(fmax(xx, yy), zz);
        *min = fmin(fmin(xx, yy), zz);
        return;
    }
    double p2 = (xx - q) * (xx - q) + (yy - q) * (yy - q) + (zz - q) * (zz - q) + 2.0 * p1;
    double p = sqrt(p2 / 6.0);
    // B = (A - q I) / p, symmetric.
    double b00 = (xx - q) / p, b11 = (yy - q) / p, b22 = (zz - q) / p;
    double b01 = xy / p, b12 = yz / p, b02 = xz / p;
    double det = b00 * (b11 * b22 - b12 * b12) - b01 * (b01 * b22 - b12 * b02) + b02 * (b01 * b12 - b11 * b02);
    double r = det / 2.0;
    if (r < -1.0) r = -1.0;
    if (r > 1.0) r = 1.0;
    double phi = acos(r) / 3.0;
    *max = q + 2.0 * p * cos(phi);
    *min = q + 2.0 * p * cos(phi + 2.0 * 3.14159265358979323846 / 3.0);
}

// The symmetric part of a tensor of 6 or 9 components, as xx, yy, zz, xy, yz, xz.
static void sym(const double *t, size_t comp, double s[6]) {
    if (comp == 9) {
        s[0] = t[0];
        s[1] = t[4];
        s[2] = t[8];
        s[3] = (t[1] + t[3]) / 2.0;
        s[4] = (t[5] + t[7]) / 2.0;
        s[5] = (t[2] + t[6]) / 2.0;
    } else {
        memcpy(s, t, 6 * sizeof(*s));
    }
}

static double von_mises(const double s[6]) {
    double xx = s[0], yy = s[1], zz = s[2], xy = s[3], yz = s[4], xz = s[5];
    double a = xx - yy, b = yy - zz, c = zz - xx;
    return sqrt(0.5 * (a * a + b * b + c * c) + 3.0 * (xy * xy + yz * yz + xz * xz));
}

// A request error that starts with the array's name, which may hold any bytes.
static bool array_error(Arena *a, Err *err, const Array *in, Str rest) {
    if (!err) return false;
    Buf b = {};
    buf_char(&b, '`');
    buf_str(&b, in->name);
    buf_fmt(&b, "` has %zu components, ", in->components);
    buf_str(&b, rest);
    *err = (Err){SIMRES_REQUEST, buf_take(&b, a)};
    return false;
}

bool array_scalar(Arena *a, const Array *in, Component c, F64List *out, Err *err) {
    size_t comp = in->components;
    if (c.kind == COMP_AUTO) {
        if (comp == 1)
            c = (Component){COMP_INDEX, 0};
        else if (comp == 3)
            c.kind = COMP_MAGNITUDE;
        else if (comp == 6 || comp == 9)
            c.kind = COMP_VON_MISES;
        else
            return array_error(a, err, in, S("so pick one with `Index(i)` or `Magnitude`"));
    }
    if (c.kind == COMP_INDEX && c.index >= comp)
        return array_error(a, err, in, str_fmt(a, "so component %zu does not exist", c.index));
    bool tensor = c.kind == COMP_VON_MISES || c.kind == COMP_MAX_PRINCIPAL || c.kind == COMP_MIN_PRINCIPAL;
    if (tensor && comp != 6 && comp != 9)
        return array_error(a, err, in, S("but this needs a symmetric tensor (6 components) or a full tensor (9)"));

    size_t n = tuples(in);
    double *v = NEW_N(a, double, n);
    const double *values = in->values.items;
    switch (c.kind) {
    case COMP_INDEX:
        for (size_t t = 0; t < n; t++) v[t] = values[t * comp + c.index];
        break;
    case COMP_MAGNITUDE:
        for (size_t t = 0; t < n; t++) {
            double sum = -0.0;
            for (size_t k = 0; k < comp; k++) sum += values[t * comp + k] * values[t * comp + k];
            v[t] = sqrt(sum);
        }
        break;
    default:
        for (size_t t = 0; t < n; t++) {
            double s[6], hi, lo;
            sym(values + t * comp, comp, s);
            if (c.kind == COMP_VON_MISES) {
                v[t] = von_mises(s);
            } else {
                principal_stresses(s, &hi, &lo);
                v[t] = c.kind == COMP_MAX_PRINCIPAL ? hi : lo;
            }
        }
        break;
    }
    *out = (F64List){v, n, n};
    return true;
}
