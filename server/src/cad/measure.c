// The numbers of a part: walls, solids, the STL and what `build` answers about them (`thin_walls`, `_pieces`,
// `measure`, `_describe`). Sampling and order are copied from cad_build.py, as the answers depend on them.
#include "cad/measure.h"
#include "base/os.h"
#include <assert.h>
#include <math.h>
#include <stdio.h>

constexpr double PLA_DENSITY_G_PER_CM3 = 1.24;
constexpr double MIN_DIM_MM = 0.4;
constexpr double LINE_MM = 0.4;
constexpr double THIN_WALL_MM = 2 * LINE_MM;
constexpr int WALL_SAMPLES = 4000; // over all faces
constexpr size_t STL_HEADER = 84;
constexpr size_t STL_RECORD = 50;

double pairwise_sum(const double *x, size_t n) {
    if (n < 8) {
        double sum = 0;
        for (size_t i = 0; i < n; i++) sum += x[i];
        return sum;
    }
    if (n <= 128) {
        double r[8];
        for (int k = 0; k < 8; k++) r[k] = x[k];
        size_t i = 8;
        for (; i < n - n % 8; i += 8)
            for (int k = 0; k < 8; k++) r[k] += x[i + k];
        double sum = ((r[0] + r[1]) + (r[2] + r[3])) + ((r[4] + r[5]) + (r[6] + r[7]));
        for (; i < n; i++) sum += x[i];
        return sum;
    }
    size_t half = n / 2;
    half -= half % 8;
    return pairwise_sum(x, half) + pairwise_sum(x + half, n - half);
}

void counter_add(Arena *a, Counter *counter, Str name, int count) {
    list_for(Corner, c, counter) {
        if (str_eq(c->name, name)) {
            c->count += count;
            return;
        }
    }
    list_push(a, counter, (Corner){name, count});
}

int counter_get(const Counter *counter, Str name) {
    list_for(Corner, c, counter) if (str_eq(c->name, name)) return c->count;
    return 0;
}

int face_samples(Arena *a, Occ face, int n, OccPoint **out) {
    OccFace info;
    if (!occ_face_info(face, &info)) return -1;
    *out = NEW_N(a, OccPoint, (size_t)n * (size_t)n);
    if (!(fabs(info.u0) < 1e6 && fabs(info.u1) < 1e6 && fabs(info.v0) < 1e6 && fabs(info.v1) < 1e6)) return 0;
    int count = 0;
    for (int i = 0; i < n; i++) {
        for (int j = 0; j < n; j++) {
            double u = info.u0 + (info.u1 - info.u0) * (i + 0.5) / n;
            double v = info.v0 + (info.v1 - info.v0) * (j + 0.5) / n;
            if (occ_face_has(face, u, v) && occ_face_at(face, u, v, &(*out)[count])) count++;
        }
    }
    return count;
}

// ---- walls ----------------------------------------------------------------------------------------------------------

typedef struct Found {
    Wall wall;
    size_t order;
} Found;

// Equally thick places differ in the last digits, and not the same way on every computer or version of the kernel.
// They count as equal, and the first one found stays first, so that a part gets the same answer everywhere.
static double same_everywhere(double mm) { return round(mm * 1e6); }

static int thinnest_first(const void *x, const void *y) {
    const Found *a = x, *b = y;
    double p = same_everywhere(a->wall.mm), q = same_everywhere(b->wall.mm);
    if (p != q) return p < q ? -1 : 1;
    return a->order < b->order ? -1 : 1;
}

// The thinnest places found, one per pair of faces. Sampled, so a thin spot between samples can be missed. Only
// opposite, roughly parallel surfaces count as a wall: every sharp edge gets thin at its tip.
bool thin_walls(Arena *a, Occ s, double limit, WallList *out, Err *err) {
    *out = (WallList){};
    Occ *faces = nullptr;
    int count = occ_subs(s, OCC_FACE, &faces);
    OccRays *rays = occ_rays(s);
    if (count < 0 || !rays) return kernel_failed(a, err);
    int per_face = (int)sqrt((double)WALL_SAMPLES / MAX(1, count));
    per_face = MAX(2, MIN(9, per_face));

    LIST(Found) walls = {};
    Index *pairs = index_new(a, (size_t)count);
    Arena *scratch = arena_new();
    for (int f = 0; f < count; f++) {
        OccPoint *points;
        int n = face_samples(scratch, faces[f], per_face, &points);
        if (n < 0) {
            arena_free(scratch);
            return kernel_failed(a, err);
        }
        for (int i = 0; i < n; i++) {
            V point = points[i].at, normal = points[i].normal;
            OccHit hit;
            OccPoint there;
            if (!occ_rays_first(rays, v_sub(point, v_scale(normal, 1e-4)), v_scale(normal, -1), limit, &hit)) continue;
            if (!occ_face_at(hit.face, hit.u, hit.v, &there) || v_dot(there.normal, normal) > -0.9) continue;
            double mm = hit.distance + 1e-4;
            V middle = v_sub(
                point, (V){normal.x * hit.distance / 2, normal.y * hit.distance / 2, normal.z * hit.distance / 2});
            uint64_t x = occ_key(faces[f]), y = occ_key(hit.face);
            uint64_t key[2] = {MIN(x, y), MAX(x, y)};
            Str bytes = {(const char *)key, sizeof key};
            size_t at;
            if (!index_get(pairs, bytes, &at)) {
                index_put(pairs, str_dup(a, bytes), walls.len);
                list_push(a, &walls, (Found){{mm, middle, normal}, walls.len});
            } else if (same_everywhere(mm) < same_everywhere(walls.items[at].wall.mm)) {
                walls.items[at].wall = (Wall){mm, middle, normal};
            }
        }
        arena_reset(scratch);
    }
    arena_free(scratch);
    if (walls.len) qsort(walls.items, walls.len, sizeof *walls.items, thinnest_first);
    list_for(Found, it, &walls) list_push(a, out, it->wall);
    return true;
}

// Standing walls need two lines of a 0.4 mm nozzle; a lying skin needs two layers.
bool wall_too_thin(const Wall *w) { return w->mm < (fabs(w->normal.z) > 0.7 ? 0.4 : THIN_WALL_MM) - 1e-3; }

// ---- solids ---------------------------------------------------------------------------------------------------------

typedef struct Piece {
    Occ solid;
    double volume; // without its sign
    Bounds box;
    size_t order;
} Piece;

static int largest_first(const void *x, const void *y) {
    const Piece *a = x, *b = y;
    // Pieces as large as each other go by their place: see `same_everywhere`.
    const double p[] = {-round_to(a->volume, 3), a->box.min.x, a->box.min.y, a->box.min.z};
    const double q[] = {-round_to(b->volume, 3), b->box.min.x, b->box.min.y, b->box.min.z};
    for (size_t i = 0; i < COUNT_OF(p); i++)
        if (round_to(p[i], 3) != round_to(q[i], 3)) return p[i] < q[i] ? -1 : 1;
    return a->order < b->order ? -1 : 1;
}

double pieces_of(Arena *a, const Occ *shapes, int count, int limit, Json *out) {
    LIST(Piece) pieces = {};
    for (int i = 0; i < count; i++) {
        if (!shapes[i]) continue;
        Occ *solids = nullptr;
        int n = occ_subs(shapes[i], OCC_SOLID, &solids);
        for (int j = 0; j < n; j++) {
            double volume = fabs(occ_volume(solids[j]));
            if (volume <= 1e-3) continue;
            Bounds box = {};
            occ_bounds(solids[j], &box);
            list_push(a, &pieces, (Piece){solids[j], volume, box, pieces.len});
        }
    }
    if (pieces.len) qsort(pieces.items, pieces.len, sizeof *pieces.items, largest_first);
    *out = json_arr();
    size_t most = (size_t)MAX(limit, 0);
    for (size_t i = 0; i < pieces.len && i < most; i++) {
        const Bounds *box = &pieces.items[i].box;
        Json entry = json_obj();
        json_set(a, &entry, "mm3", json_from_f64(round_to(pieces.items[i].volume, 3)));
        json_set(a, &entry, "min", point_json(a, box->min, 2));
        json_set(a, &entry, "max", point_json(a, box->max, 2));
        json_push(a, out, entry);
    }
    if (pieces.len > most) {
        Json entry = json_obj();
        json_set(a, &entry, "more", json_from_u64(pieces.len - most));
        json_push(a, out, entry);
    }
    // Python's sum() of floats keeps what each addition lost (Neumaier).
    double sum = 0, lost = 0;
    list_for(Piece, p, &pieces) {
        double next = sum + p->volume;
        lost += fabs(sum) >= fabs(p->volume) ? (sum - next) + p->volume : (p->volume - next) + sum;
        sum = next;
    }
    return sum + lost;
}

// ---- the STL --------------------------------------------------------------------------------------------------------

static void put_floats(char *at, V v) {
    float f[3] = {(float)v.x, (float)v.y, (float)v.z};
    memcpy(at, f, sizeof f);
}

bool stl_write(Occ s, Str path, Err *err) {
    Arena *a = cad_arena;
    OccMesh mesh;
    if (!occ_mesh(s, CAD_STL_TOLERANCE_MM, true, CAD_STL_ANGLE_RAD, &mesh)) return kernel_failed(a, err);
    if (mesh.triangle_count > UINT32_MAX) return fail(a, err, 0, "too many triangles for an STL");
    size_t size = STL_HEADER + STL_RECORD * mesh.triangle_count;
    char *data = xmalloc(size);
    uint32_t count = (uint32_t)mesh.triangle_count;
    memcpy(data + 80, &count, sizeof count);
    for (size_t t = 0; t < mesh.triangle_count; t++) {
        char *record = data + STL_HEADER + STL_RECORD * t;
        V p[3];
        for (int k = 0; k < 3; k++) p[k] = mesh.points[mesh.corners[t][k]];
        V n = v_cross(v_sub(p[1], p[0]), v_sub(p[2], p[0]));
        put_floats(record, v_unit(n));
        for (int k = 0; k < 3; k++) put_floats(record + 12 * (k + 1), p[k]);
    }
    bool written = file_write(a, path, (Str){data, size}, 0644, err);
    free(data);
    return written;
}

typedef float Triangle[3][3];

// The corners of a binary STL as stl_write makes them; anything else holds no triangles.
static size_t stl_read(Str data, Triangle **out) {
    uint32_t count = 0;
    if (data.len >= STL_HEADER) memcpy(&count, data.ptr + 80, sizeof count);
    if (data.len < STL_HEADER || data.len != STL_HEADER + STL_RECORD * (size_t)count) count = 0;
    Triangle *triangles = xmalloc(sizeof(Triangle) * ((size_t)count + 1));
    for (size_t t = 0; t < count; t++)
        memcpy(triangles[t], data.ptr + STL_HEADER + STL_RECORD * t + 12, sizeof(Triangle));
    *out = triangles;
    return count;
}

// A set of keys of three words that numbers them, growing as it fills: a mesh has millions of corners.
typedef struct Numbering {
    uint64_t (*keys)[3];
    uint32_t *slots; // the number plus 1, or 0
    size_t count, room, mask;
} Numbering;

static size_t hash_words(const uint64_t key[3]) {
    uint64_t h = key[0];
    for (int i = 1; i < 3; i++) h = (h ^ (h >> 32)) * 0x9e3779b97f4a7c15u + key[i];
    h = (h ^ (h >> 30)) * 0xbf58476d1ce4e5b9u;
    h = (h ^ (h >> 27)) * 0x94d049bb133111ebu;
    return (size_t)(h ^ (h >> 31));
}

static void numbering_grow(Numbering *n) {
    size_t size = n->mask ? (n->mask + 1) * 2 : 1024;
    n->room = size / 2;
    n->mask = size - 1;
    n->keys = xrealloc(n->keys, n->room * sizeof *n->keys);
    free(n->slots);
    n->slots = xmalloc(size * sizeof *n->slots);
    for (size_t i = 0; i < n->count; i++) {
        size_t at = hash_words(n->keys[i]) & n->mask;
        while (n->slots[at]) at = (at + 1) & n->mask;
        n->slots[at] = (uint32_t)i + 1;
    }
}

static uint32_t number_of(Numbering *n, const uint64_t key[3]) {
    if (n->count == n->room) numbering_grow(n);
    size_t at = hash_words(key) & n->mask;
    for (; n->slots[at]; at = (at + 1) & n->mask)
        if (memcmp(n->keys[n->slots[at] - 1], key, sizeof *n->keys) == 0) return n->slots[at] - 1;
    memcpy(n->keys[n->count], key, sizeof *n->keys);
    n->slots[at] = (uint32_t)++n->count;
    return (uint32_t)n->count - 1;
}

// round(c, 5) for a float c: c * 1e5 is exact in a double, so its nearest integer (to even) is Python's result.
static uint64_t coordinate_key(float c) {
    double scaled = rint((double)c * 1e5) + 0.0;
    uint64_t bits;
    memcpy(&bits, &scaled, sizeof bits);
    return bits;
}

// Every edge between two different corners is shared by exactly two triangles.
static bool watertight_mesh(const Triangle *triangles, size_t count) {
    Numbering corners = {}, edges = {};
    uint32_t *uses = nullptr;
    size_t uses_room = 0;
    for (size_t t = 0; t < count; t++) {
        uint32_t id[3];
        for (int k = 0; k < 3; k++) {
            const uint64_t key[3] = {coordinate_key(triangles[t][k][0]), coordinate_key(triangles[t][k][1]),
                                     coordinate_key(triangles[t][k][2])};
            id[k] = number_of(&corners, key);
        }
        for (int k = 0; k < 3; k++) {
            uint32_t u = id[k], v = id[(k + 1) % 3];
            if (u == v) continue;
            const uint64_t key[3] = {MIN(u, v), MAX(u, v), 0};
            size_t before = edges.count;
            uint32_t edge = number_of(&edges, key);
            if (edges.room > uses_room) {
                uses_room = edges.room;
                uses = xrealloc(uses, uses_room * sizeof *uses);
            }
            assert(uses); // there is room for every edge that has a number
            if (edges.count > before) uses[edge] = 0;
            uses[edge]++;
        }
    }
    bool closed = edges.count > 0;
    for (size_t i = 0; i < edges.count && closed; i++) closed = uses[i] == 2;
    free(uses);
    free(corners.keys), free(corners.slots);
    free(edges.keys), free(edges.slots);
    return closed;
}

static double mesh_volume(const Triangle *triangles, size_t count) {
    double *terms = xmalloc(sizeof *terms * (count + 1));
    for (size_t t = 0; t < count; t++) {
        V p[3];
        for (int k = 0; k < 3; k++) p[k] = (V){triangles[t][k][0], triangles[t][k][1], triangles[t][k][2]};
        V n = v_cross(p[1], p[2]);
        terms[t] = v_dot(p[0], n);
    }
    double volume = pairwise_sum(terms, count) / 6;
    free(terms);
    return volume;
}

// ---- the report -----------------------------------------------------------------------------------------------------

[[gnu::format(printf, 3, 4)]] static void warn(Arena *a, Json *warnings, const char *fmt, ...) {
    va_list args;
    va_start(args, fmt);
    json_push(a, warnings, json_from_str(str_vfmt(a, fmt, args)));
    va_end(args);
}

bool measure_json(Arena *a, Occ s, Str stl, Str name, Str step, Json *out, Err *err) {
    Bounds box = {};
    if (!occ_bounds(s, &box)) return kernel_failed(a, err);
    const V sides = box.size;
    double size[3] = {round_to(sides.x, 4), round_to(sides.y, 4), round_to(sides.z, 4)};
    double volume = occ_volume(s), area = occ_area(s);
    Occ *solids = nullptr;
    int count = occ_subs(s, OCC_SOLID, &solids);
    if (count < 0) return kernel_failed(a, err);
    bool valid = occ_valid(s);

    Str data;
    if (!file_read(a, stl, SIZE_MAX, &data, err)) return false;
    Triangle *triangles;
    size_t n = stl_read(data, &triangles);
    bool watertight = watertight_mesh(triangles, n);

    Json warnings = json_arr();
    if (!valid) warn(a, &warnings, "shape is not valid; check for self-intersections or bad booleans");
    if (!watertight)
        warn(a, &warnings, "STL mesh is not watertight: some edges are not shared by exactly two triangles");
    if (count > 1) warn(a, &warnings, "%d solids: the part is several disconnected bodies", count);
    bool inside_out = false;
    // A solid that crosses itself can cancel out to a volume of rounding noise, of either sign: that is not inside out.
    for (int i = 0; i < count; i++) inside_out |= occ_volume(solids[i]) < -1e-9;
    if (inside_out) {
        warn(a, &warnings, "a solid is inside out (negative volume): a boolean failed; build that feature another way");
    } else if (watertight) {
        double meshed = mesh_volume(triangles, n);
        if (fabs(meshed - volume) > fmax(1.0, 0.01 * volume))
            warn(a, &warnings, "the STL holds %.0f mm3 but the solid %.0f mm3: they are not the same part", meshed,
                 volume);
    }
    free(triangles);
    double longest = fmax(size[0], fmax(size[1], size[2])), shortest = fmin(size[0], fmin(size[1], size[2]));
    if (longest > CAD_BED_MM)
        warn(a, &warnings, "a bounding box dimension exceeds the %g mm print bed (max %.2f mm)", CAD_BED_MM, longest);
    if (shortest < MIN_DIM_MM)
        warn(a, &warnings, "a bounding box dimension is under %g mm (min %.3f mm)", MIN_DIM_MM, shortest);

    Json bbox = json_obj();
    json_set(a, &bbox, "min", point_json(a, box.min, 4));
    json_set(a, &bbox, "max", point_json(a, box.max, 4));
    json_set(a, &bbox, "size", point_json(a, sides, 4));

    *out = json_obj();
    json_set(a, out, "ok", json_from_bool(true));
    json_set(a, out, "name", json_from_str(name));
    json_set(a, out, "step", json_from_str(step));
    json_set(a, out, "stl", json_from_str(stl));
    json_set(a, out, "bbox", bbox);
    json_set(a, out, "volume_mm3", json_from_f64(volume));
    json_set(a, out, "area_mm2", json_from_f64(area));
    json_set(a, out, "solids", json_from_i64(count));
    json_set(a, out, "valid", json_from_bool(valid));
    json_set(a, out, "watertight", json_from_bool(watertight));
    json_set(a, out, "triangles", json_from_u64(n));
    // Upper bound: a solid part at PLA density, no infill or walls.
    json_set(a, out, "solid_mass_pla_g", json_from_f64(volume / 1000.0 * PLA_DENSITY_G_PER_CM3));
    json_set(a, out, "warnings", warnings);
    return true;
}

bool describe_json(Arena *a, Occ s, Json *report, Err *err) {
    Features found;
    if (!features_of(a, s, &found, err)) return false;
    json_set(a, report, "holes", feature_lines(a, &found, 'H', 24));
    json_set(a, report, "cylinders", feature_lines(a, &found, 'C', 24));
    if (found.corners.len) json_set(a, report, "rounded_corners", corners_json(a, &found));

    WallList walls;
    if (!thin_walls(a, s, 1.0, &walls, err)) return false;
    Buf places = {};
    size_t thin = 0;
    list_for(Wall, w, &walls) {
        if (!wall_too_thin(w)) continue;
        if (thin++ >= 4) continue;
        if (thin > 1) buf_str(&places, S("; "));
        buf_str(&places, num_text(a, w->mm, 3));
        buf_str(&places, S(" mm at "));
        buf_str(&places, at_text(a, w->middle));
    }
    if (thin > 4) buf_fmt(&places, "; and %zu more", thin - 4);
    if (thin) {
        const Json *old = json_get(report, "warnings");
        Json warnings = old ? *old : json_arr();
        warn(a, &warnings, "walls a %g mm nozzle may not print: %.*s", LINE_MM, STR_ARG(buf_view(&places)));
        json_set(a, report, "warnings", warnings);
    }
    buf_free(&places);
    return true;
}
