// How a part sits against another body (`fit`), and what changed from one solid to another (`compare`).
#include "cad/measure.h"
#include "cad/occ_inspect.h"
#include <math.h>
#include <stdio.h>

constexpr double GAP_LIMIT_MM = 5.0;
constexpr double TOUCH_MM = 1e-3;

static bool boxes_meet(Occ a, Occ b) {
    Bounds x = {}, y = {};
    occ_bounds(a, &x); // a shape with nothing in it has a box of zeros
    occ_bounds(b, &y);
    return x.min.x <= y.max.x && x.min.y <= y.max.y && x.min.z <= y.max.z && y.min.x <= x.max.x && y.min.y <= x.max.y &&
           y.min.z <= x.max.z;
}

// ---- fit ------------------------------------------------------------------------------------------------------------

static Str face_name(Arena *a, Occ face) {
    static const char *const kinds[] = {"plane",   "cylinder",   "cone",      "sphere", "torus", "bezier",
                                        "bspline", "revolution", "extrusion", "offset", "other"};
    OccFace info;
    if (!occ_face_info(face, &info)) return S("face");
    if (info.type == OCC_PLANE) {
        OccPoint point = {};
        occ_face_at(face, info.u0, info.v0, &point);
        const double normal[3] = {point.normal.x, point.normal.y, point.normal.z};
        const double at[3] = {point.at.x, point.at.y, point.at.z};
        for (int i = 0; i < 3; i++)
            if (fabs(normal[i]) > 0.99999)
                return str_fmt(a, "flat %c=%.*s facing %c%c", "xyz"[i], STR_ARG(num_text(a, at[i], 2)),
                               normal[i] > 0 ? '+' : '-', "XYZ"[i]);
        return str_fmt(a, "flat facing %.*s", STR_ARG(at_text(a, point.normal)));
    }
    if (info.type == OCC_CYLINDER) {
        Str name = axis_name(a, info.axis);
        const double origin[3] = {info.origin.x, info.origin.y, info.origin.z};
        Buf line = {};
        buf_fmt(&line, "round %.*s mm along %.*s", STR_ARG(num_text(a, 2 * info.r, 3)), STR_ARG(name));
        for (int i = 0; i < 3 && name.len == 1; i++)
            if ("XYZ"[i] != name.ptr[0]) buf_fmt(&line, " %c=%.*s", "xyz"[i], STR_ARG(num_text(a, origin[i], 2)));
        return buf_take(&line, a);
    }
    V centre = {};
    occ_inspect_centre(face, &centre);
    const char *kind = (size_t)info.type < COUNT_OF(kinds) ? kinds[info.type] : "other";
    return str_fmt(a, "%s surface near %.*s", kind, STR_ARG(at_text(a, centre)));
}

typedef struct Sized {
    Occ face;
    double area;
    size_t order;
} Sized;

static int largest_face(const void *x, const void *y) {
    const Sized *a = x, *b = y;
    if (a->area != b->area) return a->area > b->area ? -1 : 1;
    return a->order < b->order ? -1 : 1;
}

typedef struct Gap {
    double nearest; // rounded
    Json json;
    size_t order;
} Gap;

static int nearest_gap(const void *x, const void *y) {
    const Gap *a = x, *b = y;
    if (a->nearest != b->nearest) return a->nearest < b->nearest ? -1 : 1;
    return a->order < b->order ? -1 : 1;
}

bool fit_json(Arena *a, Occ part, Occ other, Json *out, Err *err) {
    double volume = 0;
    Json pieces = json_arr();
    bool meet = boxes_meet(part, other);
    if (meet) {
        Occ shared = occ_common(part, other);
        if (!shared) return kernel_failed(a, err);
        volume = pieces_of(a, &shared, 1, 6, &pieces);
    }
    OccRays *rays = occ_rays(part);
    OccInside *inside = occ_inside(part);
    Occ *faces = nullptr;
    int count = occ_subs(other, OCC_FACE, &faces);
    if (!rays || !inside || count < 0) return kernel_failed(a, err);
    Sized *sized = NEW_N(a, Sized, (size_t)count + 1);
    for (int i = 0; i < count; i++) sized[i] = (Sized){faces[i], occ_area(faces[i]), (size_t)i};
    qsort(sized, (size_t)count, sizeof *sized, largest_face);

    LIST(Gap) gaps = {};
    for (int f = 0; f < count && f < 60; f++) {
        OccPoint *points;
        int tried = face_samples(a, sized[f].face, 7, &points);
        if (tried < 0) return kernel_failed(a, err);
        double low = INFINITY, high = -INFINITY;
        int found = 0;
        for (int i = 0; i < tried; i++) {
            V point = points[i].at, normal = points[i].normal;
            OccHit hit;
            double gap;
            if (occ_inside_has(inside, point)) {
                if (!occ_rays_first(rays, point, v_scale(normal, -1), GAP_LIMIT_MM, &hit)) continue;
                gap = -hit.distance;
            } else {
                // From just behind the face, or a part that touches it would be passed over.
                if (!occ_rays_first(rays, v_sub(point, v_scale(normal, TOUCH_MM)), normal, GAP_LIMIT_MM + TOUCH_MM,
                                    &hit))
                    continue;
                gap = hit.distance - TOUCH_MM;
            }
            low = fmin(low, gap);
            high = fmax(high, gap);
            found++;
        }
        if (!found) continue;
        Json range = json_arr();
        json_push(a, &range, json_from_f64(round_to(low, 3)));
        json_push(a, &range, json_from_f64(round_to(high, 3)));
        Json entry = json_obj();
        json_set(a, &entry, "face", json_from_str(face_name(a, sized[f].face)));
        json_set(a, &entry, "gap_mm", range);
        json_set(a, &entry, "covered", json_from_str(str_fmt(a, "%.0f%%", rint(100.0 * found / tried))));
        list_push(a, &gaps, (Gap){round_to(low, 3), entry, gaps.len});
    }
    if (gaps.len) qsort(gaps.items, gaps.len, sizeof *gaps.items, nearest_gap);

    *out = json_obj();
    // Python's sum() of nothing is the whole number 0.
    bool none = meet && pieces.arr.len == 0;
    json_set(a, out, "overlap_mm3", none ? json_from_i64(0) : json_from_f64(round_to(volume, 3)));
    if (pieces.arr.len) {
        json_set(a, out, "overlaps_at", pieces);
    } else if (gaps.len && gaps.items[0].nearest < -0.01) {
        json_set(a, out, "note",
                 json_lit("the overlap could not be worked out, but the negative gaps show there is one"));
    } else if (!gaps.len) {
        double nearest = occ_distance(part, other, nullptr, nullptr);
        if (nearest < 0) return kernel_failed(a, err);
        json_set(a, out, "nearest_mm", json_from_f64(round_to(nearest, 3)));
    }
    Json list = json_arr();
    for (size_t i = 0; i < gaps.len && i < 24; i++) json_push(a, &list, gaps.items[i].json);
    json_set(a, out, "gaps", list);
    if (gaps.len > 24) json_set(a, out, "more_gaps", json_from_u64(gaps.len - 24));
    return true;
}

// ---- compare --------------------------------------------------------------------------------------------------------

// What `from` has and `without` has not.
static bool difference(Arena *a, Occ from, Occ without, double *volume, Json *at, Err *err) {
    Occ left = from;
    if (boxes_meet(from, without)) {
        left = occ_cut(from, &without, 1);
        if (!left) return kernel_failed(a, err);
    }
    *volume = pieces_of(a, &left, 1, 6, at);
    return true;
}

typedef LIST(Str) Lines;

// Every hole and cylinder as one line, with how often each line comes.
static bool feature_counts(Arena *a, Occ shape, Lines *lines, Index **index, int **counts, Err *err) {
    Features found;
    if (!features_of(a, shape, &found, err)) return false;
    *index = index_new(a, found.found.len);
    *counts = NEW_N(a, int, found.found.len + 1);
    list_for(Feature, f, &found.found) {
        Str line = str_fmt(a, "%s %.*s: %.*s", f->steps.items[0].concave ? "hole" : "cylinder",
                           STR_ARG(feature_shape_text(a, f)), STR_ARG(feature_place_text(a, f)));
        size_t at;
        if (!index_get(*index, line, &at)) {
            at = lines->len;
            index_put(*index, line, at);
            list_push(a, lines, line);
        }
        (*counts)[at]++;
    }
    return true;
}

// The lines that are more often in the first than in the second, at most twelve.
static void more_of(Arena *a, Json *out, const char *name, const Lines *mine, const int *counts, const Index *other,
                    const int *other_counts) {
    Json lines = json_arr();
    size_t total = 0;
    for (size_t i = 0; i < mine->len; i++) {
        size_t at;
        if (index_get(other, mine->items[i], &at) && other_counts[at] >= counts[i]) continue;
        if (total++ < 12) json_push(a, &lines, json_from_str(mine->items[i]));
    }
    if (!total) return;
    if (total > 12) json_push(a, &lines, json_from_str(str_fmt(a, "and %zu more", total - 12)));
    json_set(a, out, name, lines);
}

bool compare_json(Arena *a, Occ was, Occ now, Json *out, Err *err) {
    double before = occ_volume(was), after = occ_volume(now), added, removed;
    Json added_at, removed_at;
    if (!difference(a, now, was, &added, &added_at, err) || !difference(a, was, now, &removed, &removed_at, err))
        return false;
    Json volumes = json_arr();
    json_push(a, &volumes, json_from_f64(round_to(before, 2)));
    json_push(a, &volumes, json_from_f64(round_to(after, 2)));
    *out = json_obj();
    json_set(a, out, "volume_mm3", volumes);

    // The kernel's booleans can fail without saying so; the volumes have to add up.
    if (fabs(before + added - removed - after) > fmax(0.01, 1e-4 * fmax(fabs(before), fabs(after)))) {
        json_set(a, out, "note",
                 json_lit("where it changed could not be worked out reliably; compare the numbers and look at both"));
    } else if (!added_at.arr.len && !removed_at.arr.len) {
        json_set(a, out, "same_shape", json_from_bool(true));
        return true;
    } else {
        json_set(a, out, "material_added", added_at);
        json_set(a, out, "material_removed", removed_at);
    }
    Lines old_lines = {}, new_lines = {};
    Index *old_index, *new_index;
    int *old_counts, *new_counts;
    if (!feature_counts(a, was, &old_lines, &old_index, &old_counts, err) ||
        !feature_counts(a, now, &new_lines, &new_index, &new_counts, err))
        return false;
    more_of(a, out, "features_gone", &old_lines, old_counts, new_index, new_counts);
    more_of(a, out, "features_new", &new_lines, new_counts, old_index, old_counts);
    return true;
}
