// Cuts through a volume mesh. Section planes and streamlines both start from the same split of every 3D cell into
// tetrahedra over its corner nodes; a plane cut is marching tetrahedra.
#include "base/os.h"
#include "simres/simres.h"

#include <math.h>

// Also declared in streamlines.c.
int simres_cell_tets(const Dataset *d, size_t i, uint32_t out[6][4]);

// The tetrahedra of cell i, over its corner nodes. 0 for a cell that is not solid, is cut short, or is a polyhedron.
int simres_cell_tets(const Dataset *d, size_t i, uint32_t out[6][4]) {
    // Local corner numbers. A hexahedron's six are all around the diagonal 0-6.
    static const uint8_t TET[1][4] = {{0, 1, 2, 3}};
    static const uint8_t HEX[6][4] = {{0, 1, 2, 6}, {0, 2, 3, 6}, {0, 3, 7, 6},
                                      {0, 7, 4, 6}, {0, 4, 5, 6}, {0, 5, 1, 6}};
    static const uint8_t VOXEL[6][4] = {{0, 1, 3, 7}, {0, 3, 2, 7}, {0, 2, 6, 7},
                                        {0, 6, 4, 7}, {0, 4, 5, 7}, {0, 5, 1, 7}};
    static const uint8_t WEDGE[3][4] = {{0, 1, 2, 5}, {0, 1, 5, 4}, {0, 4, 5, 3}};
    static const uint8_t PYRAMID[2][4] = {{0, 1, 2, 4}, {0, 2, 3, 4}};
    const uint8_t (*split)[4];
    int count;
    size_t corners;
    switch (d->cell_types.items[i]) {
    case CELL_TETRA:
    case CELL_QUADRATIC_TETRA: split = TET, count = 1, corners = 4; break;
    case CELL_HEXAHEDRON:
    case CELL_QUADRATIC_HEXAHEDRON:
    case CELL_TRIQUADRATIC_HEXAHEDRON: split = HEX, count = 6, corners = 8; break;
    case CELL_VOXEL: split = VOXEL, count = 6, corners = 8; break;
    case CELL_WEDGE:
    case CELL_QUADRATIC_WEDGE: split = WEDGE, count = 3, corners = 6; break;
    case CELL_PYRAMID:
    case CELL_QUADRATIC_PYRAMID: split = PYRAMID, count = 2, corners = 5; break;
    default: return 0;
    }
    size_t n;
    const uint32_t *c = dataset_cell(d, i, &n);
    if (n < corners) return 0;
    for (int t = 0; t < count; t++)
        for (int k = 0; k < 4; k++) out[t][k] = c[split[t][k]];
    return count;
}

// The vertex of each cut edge. An edge is the key a << 32 | b with a < b, so 0 is never a key.
typedef struct Edge {
    uint64_t key;
    uint32_t vertex;
} Edge;

typedef struct Cuts {
    const P3 *points;
    const double *d; // signed distance of each point
    double normal[3];
    Edge *edges;
    size_t mask, used;
    uint64_t seed;
    Buf positions, interp, triangles;
} Cuts;

static size_t edge_at(const Cuts *c, uint64_t key) {
    uint64_t h = key ^ c->seed;
    h ^= h >> 30;
    h *= 0xbf58476d1ce4e5b9u;
    h ^= h >> 27;
    h *= 0x94d049bb133111ebu;
    size_t at = (h ^ (h >> 31)) & c->mask;
    while (c->edges[at].key && c->edges[at].key != key) at = (at + 1) & c->mask;
    return at;
}

static void grow_edges(Cuts *c) {
    Edge *old = c->edges;
    size_t old_size = old ? c->mask + 1 : 0, size = old_size ? old_size * 2 : 1024;
    c->edges = xmalloc(size * sizeof(*c->edges));
    c->mask = size - 1;
    for (size_t i = 0; i < old_size; i++)
        if (old[i].key) c->edges[edge_at(c, old[i].key)] = old[i];
    free(old);
}

// The vertex where the edge between points a and b crosses the plane, made once per edge.
static uint32_t vertex(Cuts *c, uint32_t a, uint32_t b) {
    if (a > b) {
        uint32_t t = a;
        a = b;
        b = t;
    }
    uint64_t key = (uint64_t)a << 32 | b;
    if (c->used * 3 >= c->mask * 2) grow_edges(c);
    size_t at = edge_at(c, key);
    if (c->edges[at].key) return c->edges[at].vertex;
    double da = c->d[a], db = c->d[b];
    double t = da / (da - db);
    P3 pos;
    for (int k = 0; k < 3; k++) pos.v[k] = c->points[a].v[k] * (1.0 - t) + c->points[b].v[k] * t;
    uint32_t v = (uint32_t)(c->positions.len / sizeof(P3));
    CutPoint p = {a, b, t};
    buf_add(&c->positions, &pos, sizeof(pos));
    buf_add(&c->interp, &p, sizeof(p));
    c->edges[at] = (Edge){key, v};
    c->used++;
    return v;
}

static double dot(const double a[3], const double b[3]) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }

// Adds a triangle, turned to face the plane's normal. Triangles with no area are left out.
static void push_triangle(Cuts *c, uint32_t i, uint32_t j, uint32_t k) {
    const P3 *positions = (const P3 *)c->positions.ptr;
    P3 p0 = positions[i], p1 = positions[j], p2 = positions[k];
    double e1[3], e2[3], e12[3], e20[3];
    for (int x = 0; x < 3; x++) {
        e1[x] = p1.v[x] - p0.v[x];
        e2[x] = p2.v[x] - p0.v[x];
        e12[x] = p2.v[x] - p1.v[x];
        e20[x] = p0.v[x] - p2.v[x];
    }
    double cross[3] = {e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2], e1[0] * e2[1] - e1[1] * e2[0]};
    double longest = fmax(fmax(fmax(0.0, dot(e1, e1)), dot(e12, e12)), dot(e20, e20));
    if (dot(cross, cross) <= 1e-24 * longest * longest) return;
    Tri t = {{i, j, k}};
    if (dot(cross, c->normal) < 0.0) {
        t.v[1] = k;
        t.v[2] = j;
    }
    buf_add(&c->triangles, &t, sizeof(t));
}

static void cut_tet(Cuts *c, const uint32_t ids[4]) {
    bool above[4];
    int count = 0;
    for (int i = 0; i < 4; i++) {
        double v = c->d[ids[i]];
        if (!isfinite(v)) return;
        above[i] = v >= 0.0;
        count += above[i];
    }
    if (count == 1 || count == 3) { // one corner alone on its side: a single triangle
        int lone = 0;
        while (above[lone] != (count == 1)) lone++;
        uint32_t tri[3];
        for (int i = 0, k = 0; i < 4; i++)
            if (i != lone) tri[k++] = vertex(c, ids[lone], ids[i]);
        push_triangle(c, tri[0], tri[1], tri[2]);
    } else if (count == 2) { // two on each side: a quad, taken as two triangles
        uint32_t a[2] = {}, b[2] = {};
        for (int i = 0, na = 0, nb = 0; i < 4; i++) {
            if (above[i])
                a[na++] = ids[i];
            else
                b[nb++] = ids[i];
        }
        uint32_t q0 = vertex(c, a[0], b[0]);
        uint32_t q1 = vertex(c, a[1], b[0]);
        uint32_t q2 = vertex(c, a[1], b[1]);
        uint32_t q3 = vertex(c, a[0], b[1]);
        push_triangle(c, q0, q1, q2);
        push_triangle(c, q0, q2, q3);
    }
}

void plane_section(Arena *a, const Dataset *d, CutPlane plane, Section *out) {
    *out = (Section){};
    double len = sqrt(dot(plane.normal.v, plane.normal.v));
    if (!isfinite(len) || len == 0.0) return;
    Cuts c = {.points = d->points.items};
    double inv = 1.0 / len;
    for (int k = 0; k < 3; k++) c.normal[k] = plane.normal.v[k] * inv;
    double *dist = xmalloc(d->points.len * sizeof(*dist));
    for (size_t i = 0; i < d->points.len; i++) {
        double w[3];
        for (int k = 0; k < 3; k++) w[k] = d->points.items[i].v[k] - plane.origin.v[k];
        dist[i] = dot(w, c.normal);
    }
    c.d = dist;
    random_bytes(&c.seed, sizeof(c.seed));
    grow_edges(&c);
    size_t cells = dataset_cells(d);
    for (size_t i = 0; i < cells; i++) {
        if (d->cell_types.items[i] == CELL_POLYHEDRON) {
            out->skipped_cells++;
            continue;
        }
        uint32_t tets[6][4];
        int n = simres_cell_tets(d, i, tets);
        for (int t = 0; t < n; t++) cut_tet(&c, tets[t]);
    }
    size_t vertices = c.positions.len / sizeof(P3), triangles = c.triangles.len / sizeof(Tri);
    out->positions.items = arena_copy(a, c.positions.ptr, c.positions.len);
    out->positions.len = out->positions.cap = vertices;
    out->interp.items = arena_copy(a, c.interp.ptr, c.interp.len);
    out->interp.len = out->interp.cap = vertices;
    out->triangles.items = arena_copy(a, c.triangles.ptr, c.triangles.len);
    out->triangles.len = out->triangles.cap = triangles;
    buf_free(&c.positions);
    buf_free(&c.interp);
    buf_free(&c.triangles);
    free(c.edges);
    free(dist);
}
