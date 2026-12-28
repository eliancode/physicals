// `physical-cad inspect`: the numbers of finished STEP files. Flat faces, overhangs on the bed, and the whole answer.
#include "base/os.h"
#include "cad/measure.h"
#include "cad/occ_inspect.h"
#include <assert.h>
#include <math.h>
#include <stdio.h>

constexpr double OVERHANG_MESH_MM = 0.05;
constexpr double OVERHANG_MESH_RAD = 0.2;

bool step_load(Arena *a, Str path, Occ *out, Err *err) {
    Str name = path_name(path), ext = path_ext(path);
    if (!str_eq_nocase(ext, S("step")) && !str_eq_nocase(ext, S("stp"))) {
        fail(a, err, 0, "%.*s is not a STEP file; `cad_build` writes one next to the part's source", STR_ARG(name));
        return false;
    }
    if (!file_exists(path)) {
        fail(a, err, 0, "FileNotFoundError: %.*s", STR_ARG(path));
        return false;
    }
    Occ shape = occ_read_step(str_c(a, path));
    // A file that is not STEP at all holds no solid either, and the kernel's sentence about it says no more.
    if (!shape && !str_has(str_from(occ_error()), S("is not a STEP file"))) {
        fail(a, err, 0, "cannot read %.*s: %s", STR_ARG(name), occ_error());
        return false;
    }
    Occ *solids = nullptr;
    if (!shape || occ_subs(shape, OCC_SOLID, &solids) <= 0) {
        fail(a, err, 0, "%.*s contains no solid", STR_ARG(name));
        return false;
    }
    *out = shape;
    return true;
}

// ---- flat faces -----------------------------------------------------------------------------------------------------

typedef struct Level {
    int axis;
    double at;
    char sign;
    double area;
    size_t order;
} Level;
typedef LIST(Level) Levels;

static int largest_level(const void *x, const void *y) {
    const Level *a = x, *b = y;
    if (a->area != b->area) return a->area > b->area ? -1 : 1;
    return a->order < b->order ? -1 : 1;
}

static int by_level(const void *x, const void *y) {
    const Level *a = x, *b = y;
    if (a->at != b->at) return a->at < b->at ? -1 : 1;
    return a->sign - b->sign; // "+" before "-"
}

// The flat faces square to each axis, as `z=3 faces +Z, 640 mm2`: the part's steps, exactly.
static bool flats_json(Arena *a, Occ s, size_t limit, Json *out, Err *err) {
    Occ *faces = nullptr;
    int count = occ_subs(s, OCC_FACE, &faces);
    if (count < 0) return kernel_failed(a, err);
    Levels levels[3] = {};
    Index *seen = index_new(a, (size_t)count);
    for (int f = 0; f < count; f++) {
        OccFace info;
        OccPoint point;
        if (!occ_face_info(faces[f], &info)) return kernel_failed(a, err);
        if (info.type != OCC_PLANE || !occ_face_at(faces[f], info.u0, info.v0, &point)) continue;
        const double normal[3] = {point.normal.x, point.normal.y, point.normal.z};
        const double at[3] = {point.at.x, point.at.y, point.at.z};
        for (int i = 0; i < 3; i++) {
            if (!(fabs(normal[i]) > 0.99999)) continue;
            Level level = {.axis = i, .at = round_to(at[i], 3), .sign = normal[i] > 0 ? '+' : '-'};
            Str key = str_fmt(a, "%d%c%a", level.axis, level.sign, level.at);
            size_t slot;
            if (!index_get(seen, key, &slot)) {
                slot = levels[i].len;
                index_put(seen, key, slot);
                level.order = slot;
                list_push(a, &levels[i], level);
            }
            assert(levels[i].items); // a key was put together with its level
            levels[i].items[slot].area += occ_area(faces[f]);
        }
    }
    *out = json_obj();
    static const char *const names[3] = {"x", "y", "z"};
    for (int i = 0; i < 3; i++) {
        Levels *mine = &levels[i];
        if (mine->len) qsort(mine->items, mine->len, sizeof *mine->items, largest_level);
        size_t shown = MIN(mine->len, limit);
        if (shown) qsort(mine->items, shown, sizeof *mine->items, by_level);
        Json lines = json_arr();
        for (size_t k = 0; k < shown; k++) {
            const Level *l = &mine->items[k];
            json_push(a, &lines,
                      json_from_str(str_fmt(a, "%c=%.*s faces %c%c, %.*s mm2", "xyz"[i], STR_ARG(num_text(a, l->at, 3)),
                                            l->sign, "XYZ"[i], STR_ARG(num_text(a, l->area, 1)))));
        }
        if (mine->len > limit) json_push(a, &lines, json_from_str(str_fmt(a, "and %zu smaller", mine->len - limit)));
        json_set(a, out, names[i], lines);
    }
    return true;
}

// ---- as printed -----------------------------------------------------------------------------------------------------

typedef struct Overhang {
    double area; // rounded
    Json json;
    size_t order;
} Overhang;

static int largest_overhang(const void *x, const void *y) {
    const Overhang *a = x, *b = y;
    if (a->area != b->area) return a->area > b->area ? -1 : 1;
    return a->order < b->order ? -1 : 1;
}

typedef struct Triangles {
    V *normal;
    double *area;
    double *top; // the highest of the three corners
    bool *keep;  // it has an area
} Triangles;

// How the part sits on the bed and what hangs over, printed as modelled (Z up).
static bool printability_json(Arena *a, Occ s, Json *out, Err *err) {
    OccMesh mesh;
    if (!occ_mesh(s, OVERHANG_MESH_MM, false, OVERHANG_MESH_RAD, &mesh)) return kernel_failed(a, err);
    Occ *faces = nullptr;
    int face_count = occ_subs(s, OCC_FACE, &faces);
    if (face_count < 0) return kernel_failed(a, err);

    size_t n = mesh.triangle_count;
    Triangles t = {NEW_N(a, V, n + 1), NEW_N(a, double, n + 1), NEW_N(a, double, n + 1), NEW_N(a, bool, n + 1)};
    double floor_z = INFINITY;
    for (size_t i = 0; i < n; i++) {
        V p0 = mesh.points[mesh.corners[i][0]], p1 = mesh.points[mesh.corners[i][1]],
          p2 = mesh.points[mesh.corners[i][2]];
        V cross = v_cross(v_sub(p1, p0), v_sub(p2, p0));
        double size = sqrt(cross.x * cross.x + cross.y * cross.y + cross.z * cross.z);
        t.keep[i] = size > 1e-12;
        if (!t.keep[i]) continue;
        t.area[i] = size / 2;
        t.normal[i] = (V){cross.x / size, cross.y / size, cross.z / size};
        t.top[i] = fmax(p0.z, fmax(p1.z, p2.z));
        floor_z = fmin(floor_z, fmin(p0.z, fmin(p1.z, p2.z)));
    }

    // 1 degree of slack, so a wall drawn at exactly 45 degrees is not an overhang.
    const double steep = -sin(46 * (M_PI / 180));
    double *bed = NEW_N(a, double, n + 1);
    size_t on_bed = 0;
    size_t *starts = NEW_N(a, size_t, (size_t)face_count + 1); // the hanging triangles, sorted by face
    bool *hanging = NEW_N(a, bool, n + 1);
    for (size_t i = 0; i < n; i++) {
        if (!t.keep[i]) continue;
        if (t.top[i] < floor_z + 0.01 && t.normal[i].z < -0.99)
            bed[on_bed++] = t.area[i];
        else if (t.normal[i].z < steep && mesh.face[i] < (uint32_t)face_count) {
            hanging[i] = true;
            starts[mesh.face[i] + 1]++;
        }
    }
    for (int f = 0; f < face_count; f++) starts[f + 1] += starts[f];
    size_t *order = NEW_N(a, size_t, starts[face_count] + 1), *fill_at = NEW_N(a, size_t, (size_t)face_count + 1);
    for (size_t i = 0; i < n; i++)
        if (hanging[i]) order[starts[mesh.face[i]] + fill_at[mesh.face[i]]++] = i;

    LIST(Overhang) overhangs = {};
    double *areas = NEW_N(a, double, n + 1);
    for (int f = 0; f < face_count; f++) {
        size_t from = starts[f], count = starts[f + 1] - from;
        if (!count) continue;
        for (size_t k = 0; k < count; k++) areas[k] = t.area[order[from + k]];
        double total = pairwise_sum(areas, count);
        OccFace info;
        if (!occ_face_info(faces[f], &info)) return kernel_failed(a, err);
        bool small_bore = info.type == OCC_CYLINDER && info.r <= 5;
        if (total < 1 || small_bore) continue;
        V low = {INFINITY, INFINITY, INFINITY}, high = {-INFINITY, -INFINITY, -INFINITY};
        double steepest = -INFINITY;
        for (size_t k = 0; k < count; k++) {
            size_t i = order[from + k];
            steepest = fmax(steepest, t.normal[i].z);
            for (int c = 0; c < 3; c++) {
                V p = mesh.points[mesh.corners[i][c]];
                low = (V){fmin(low.x, p.x), fmin(low.y, p.y), fmin(low.z, p.z)};
                high = (V){fmax(high.x, p.x), fmax(high.y, p.y), fmax(high.z, p.z)};
            }
        }
        Json entry = json_obj();
        double area = round_to(total, 1);
        json_set(a, &entry, "area_mm2", json_from_f64(area));
        json_set(a, &entry, "kind", json_lit(steepest < -0.999 ? "flat ceiling" : "slope under 45 degrees"));
        json_set(a, &entry, "min", point_json(a, low, 2));
        json_set(a, &entry, "max", point_json(a, high, 2));
        list_push(a, &overhangs, (Overhang){area, entry, overhangs.len});
    }
    if (overhangs.len) qsort(overhangs.items, overhangs.len, sizeof *overhangs.items, largest_overhang);

    Json list = json_arr();
    for (size_t i = 0; i < overhangs.len && i < 8; i++) json_push(a, &list, overhangs.items[i].json);
    *out = json_obj();
    json_set(a, out, "bed_contact_mm2", json_from_f64(round_to(pairwise_sum(bed, on_bed), 1)));
    json_set(a, out, "overhangs", list);
    if (overhangs.len > 8) json_set(a, out, "more_overhangs", json_from_u64(overhangs.len - 8));

    WallList walls;
    if (!thin_walls(a, s, 8.0, &walls, err)) return false;
    Json thinnest = json_arr();
    for (size_t i = 0; i < walls.len && i < 4; i++) {
        Json wall = json_obj();
        json_set(a, &wall, "mm", json_from_f64(round_to(walls.items[i].mm, 3)));
        json_set(a, &wall, "at", point_json(a, walls.items[i].middle, 2));
        json_push(a, &thinnest, wall);
    }
    json_set(a, out, "thinnest_walls", thinnest);
    return true;
}

// ---- the answer -----------------------------------------------------------------------------------------------------

// How many faces there are of each kind of surface that is neither flat nor a cylinder.
static bool other_faces_json(Arena *a, Occ s, Json *out, Err *err) {
    static const char *const names[] = {"plane",   "cylinder",   "cone",      "sphere", "torus", "bezier",
                                        "bspline", "revolution", "extrusion", "offset", "other"};
    Occ *faces = nullptr;
    int count = occ_subs(s, OCC_FACE, &faces);
    if (count < 0) return kernel_failed(a, err);
    Counter seen = {};
    for (int f = 0; f < count; f++) {
        OccFace info;
        if (!occ_face_info(faces[f], &info)) return kernel_failed(a, err);
        if (info.type == OCC_PLANE || info.type == OCC_CYLINDER || (size_t)info.type >= COUNT_OF(names)) continue;
        counter_add(a, &seen, str_from(names[info.type]), 1);
    }
    *out = json_obj();
    list_for(Corner, c, &seen) json_set_str(a, out, c->name, json_from_i64(c->count));
    return true;
}

bool inspect_json(Arena *a, Str file, const StrList *against, Json *out, Err *err) {
    Occ shape;
    if (!step_load(a, file, &shape, err)) return false;
    Bounds box = {};
    if (!occ_bounds(shape, &box)) return kernel_failed(a, err);
    Occ *solids = nullptr;
    int solid_count = occ_subs(shape, OCC_SOLID, &solids);
    if (solid_count < 0) return kernel_failed(a, err);
    Features found;
    if (!features_of(a, shape, &found, err)) return false;

    Json bbox = json_obj();
    json_set(a, &bbox, "min", point_json(a, box.min, 3));
    json_set(a, &bbox, "max", point_json(a, box.max, 3));
    json_set(a, &bbox, "size", point_json(a, box.size, 3));

    *out = json_obj();
    json_set(a, out, "ok", json_from_bool(true));
    json_set(a, out, "bbox", bbox);
    json_set(a, out, "volume_mm3", json_from_f64(round_to(occ_volume(shape), 2)));
    json_set(a, out, "valid", json_from_bool(occ_valid(shape)));
    json_set(a, out, "holes", feature_lines(a, &found, 'H', 60));
    json_set(a, out, "cylinders", feature_lines(a, &found, 'C', 60));
    json_set(a, out, "rounded_corners", corners_json(a, &found));
    Json flats, others, printed;
    if (!flats_json(a, shape, 14, &flats, err)) return false;
    json_set(a, out, "flat_faces", flats);
    if (!other_faces_json(a, shape, &others, err)) return false;
    json_set(a, out, "other_faces", others);
    if (!printability_json(a, shape, &printed, err)) return false;
    json_set(a, out, "as_printed", printed);
    if (solid_count > 1) {
        Json pieces;
        pieces_of(a, &shape, 1, 20, &pieces);
        json_set(a, out, "solids", pieces);
    }
    if (against && against->len) {
        Json fits = json_arr();
        list_for(Str, path, against) {
            Occ other;
            Json fitted;
            if (!step_load(a, *path, &other, err) || !fit_json(a, shape, other, &fitted, err)) return false;
            Json entry = json_obj();
            json_set(a, &entry, "file", json_from_str(*path));
            for (size_t i = 0; i < fitted.obj.len; i++)
                json_set_str(a, &entry, fitted.obj.fields[i].key, fitted.obj.fields[i].value);
            json_push(a, &fits, entry);
        }
        json_set(a, out, "fit", fits);
    }
    return true;
}
