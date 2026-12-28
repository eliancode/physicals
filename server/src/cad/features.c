// Holes, cylinders and rounded corners, read from the exact surfaces (`rounds`, `features`, `feature_lines` of
// cad_build.py). Order, rounding and the sampling of the turns are part of the answers: change none of them.
#include "cad/internal.h"
#include "cad/measure.h"
#include "cad/occ_inspect.h"
#include <assert.h>
#include <math.h>
#include <stdio.h>

// One cylindrical or conical surface about an axis; the kernel's separate faces of it are merged.
typedef struct Arc {
    Round round;
    double line[6];  // the axis and the foot, rounded: equal for surfaces on one axis
    bool turns[360]; // the degrees around the axis it covers
} Arc;
typedef LIST(Arc *) Arcs;

// What makes two faces one surface.
typedef struct ArcKey {
    double line[6], d0, d1;
    int concave, type;
} ArcKey;

// numpy's round: scaled, to even, back. Not Python's round(), which round_to is.
static double np_round3(double x) { return rint(x * 1000.0) / 1000.0 + 0.0; }

static void count_turns(Arc *arc, const OccFace *info, V x, V y) {
    V axis = arc->round.axis;
    V reference = fabs(axis.z) < 0.9 ? (V){0, 0, 1} : (V){1, 0, 0};
    V e1 = v_cross(axis, reference);
    double length = sqrt(v_dot(e1, e1));
    e1 = (V){e1.x / length, e1.y / length, e1.z / length};
    V e2 = v_cross(axis, e1);
    double delta = info->u1 - info->u0, step = delta / 720;
    for (int k = 0; k <= 720; k++) { // as np.linspace(u0, u1, 721)
        double u = k == 720 ? info->u1 : (step == 0 ? k / 720.0 * delta : k * step) + info->u0;
        double c = cos(u), s = sin(u);
        V out = {c * x.x + s * y.x, c * x.y + s * y.y, c * x.z + s * y.z};
        double degrees = atan2(v_dot(out, e2), v_dot(out, e1)) * (180.0 / M_PI);
        if (!isfinite(degrees)) continue;
        arc->turns[((int)floor(degrees) % 360 + 360) % 360] = true;
    }
}

static void set_sweep(Arc *arc) {
    int covered = 0;
    for (int i = 0; i < 360; i++) covered += arc->turns[i];
    arc->round.sweep = covered == 360 ? 360 : covered - 1; // both ends reach into a degree
    arc->round.full = arc->round.sweep >= 350;             // some kernels leave a sliver at the seam
}

static double leading(V along) { // the first component that is not zero
    if (fabs(along.x) > 1e-6) return along.x;
    if (fabs(along.y) > 1e-6) return along.y;
    if (fabs(along.z) > 1e-6) return along.z;
    return along.x;
}

// The arc of one face, or nothing when the face is not round.
static bool arc_of(Occ face, Arc *arc, ArcKey *key, bool *is_round, Arena *a, Err *err) {
    OccFace info;
    *is_round = false;
    if (!occ_face_info(face, &info)) return kernel_failed(a, err);
    if (info.type != OCC_CYLINDER && info.type != OCC_CONE) return true;
    OccPoint middle;
    if (!occ_face_at(face, (info.u0 + info.u1) / 2, (info.v0 + info.v1) / 2, &middle)) return true;
    double step = 1, d0 = 2 * info.r, d1 = 2 * info.r;
    if (info.type == OCC_CONE) {
        double half = info.r2;
        step = cos(half);
        d0 = 2 * fabs(info.r + info.v0 * sin(half));
        d1 = 2 * fabs(info.r + info.v1 * sin(half));
    }
    V origin = info.origin, along = info.axis;
    double lead = leading(along);
    V axis = v_scale(along, lead > 0 ? 1.0 : lead < 0 ? -1.0 : 0.0);
    double reach = v_dot(origin, axis), toward = v_dot(along, axis);
    V foot = v_sub(origin, v_scale(axis, reach));
    double lo = reach + info.v0 * step * toward, hi = reach + info.v1 * step * toward;
    if (lo > hi) {
        double t = lo;
        lo = hi, hi = t;
        t = d0;
        d0 = d1, d1 = t;
    }
    V radial = v_sub(middle.at, foot);
    bool concave = v_dot(middle.normal, v_sub(radial, v_scale(axis, v_dot(radial, axis)))) < 0;

    V x, y;
    if (!occ_inspect_frame(face, &x, &y)) return kernel_failed(a, err);

    arc->round = (Round){.concave = concave, .d_lo = d0, .d_hi = d1, .lo = lo, .hi = hi, .origin = foot, .axis = axis};
    const double six[6] = {axis.x, axis.y, axis.z, foot.x, foot.y, foot.z};
    for (int i = 0; i < 6; i++) arc->line[i] = np_round3(six[i]);
    count_turns(arc, &info, x, y);

    memset(key, 0, sizeof *key);
    memcpy(key->line, arc->line, sizeof key->line);
    key->concave = concave;
    key->type = (int)info.type;
    key->d0 = round_to(d0, 3);
    key->d1 = step != 1 ? round_to(d1, 3) : 0;
    *is_round = true;
    return true;
}

// Every round surface of the shape, those of one kind on one axis together, in the order first met.
static bool rounds_of(Arena *a, Occ s, Arcs *out, Err *err) {
    Occ *faces = nullptr;
    int count = occ_subs(s, OCC_FACE, &faces);
    if (count < 0) return kernel_failed(a, err);
    Index *seen = index_new(a, (size_t)count);
    LIST(Arcs) groups = {};
    for (int i = 0; i < count; i++) {
        Arc *arc = NEW(a, Arc);
        ArcKey key;
        bool is_round;
        if (!arc_of(faces[i], arc, &key, &is_round, a, err)) return false;
        if (!is_round) continue;
        Str bytes = str_dup(a, (Str){(const char *)&key, sizeof key});
        size_t at;
        if (!index_get(seen, bytes, &at)) {
            at = groups.len;
            index_put(seen, bytes, at);
            list_push(a, &groups, (Arcs){});
        }
        assert(groups.items); // a key was put together with its group
        Arcs *group = &groups.items[at];
        bool merged = false;
        list_for(Arc *, it, group) {
            Arc *other = *it;
            if (arc->round.lo <= other->round.hi + 1e-3 && other->round.lo <= arc->round.hi + 1e-3) {
                other->round.lo = fmin(arc->round.lo, other->round.lo);
                other->round.hi = fmax(arc->round.hi, other->round.hi);
                for (int t = 0; t < 360; t++) other->turns[t] |= arc->turns[t];
                merged = true;
                break;
            }
        }
        if (!merged) list_push(a, group, arc);
    }
    list_for(Arcs, group, &groups) {
        list_for(Arc *, it, group) {
            set_sweep(*it);
            list_push(a, out, *it);
        }
    }
    return true;
}

// ---- texts ----------------------------------------------------------------------------------------------------------

static double feature_lo(const Feature *f) { return f->steps.items[0].lo; }
static double feature_hi(const Feature *f) { return f->steps.items[f->steps.len - 1].hi; }
static V feature_at(const Feature *f, double t) {
    return v_add(f->steps.items[0].origin, v_scale(f->steps.items[0].axis, t));
}

static double feature_size(const Feature *f) {
    double straight = INFINITY, any = INFINITY;
    for (size_t i = 0; i < f->steps.len; i++) {
        const Round *s = &f->steps.items[i];
        if (fabs(s->d_lo - s->d_hi) < 1e-6) straight = fmin(straight, s->d_lo);
        any = fmin(any, fmin(s->d_lo, s->d_hi));
    }
    return straight < INFINITY ? straight : any;
}

#define NUM(x) STR_ARG(num_text(a, (x), 3))

Str feature_shape_text(Arena *a, const Feature *f) {
    const Round *first = &f->steps.items[0];
    Str name = axis_name(a, first->axis);
    Buf text = {};
    if (f->steps.len == 1 && fabs(first->d_lo - first->d_hi) >= 1e-6)
        buf_fmt(&text, "cone %.*s to %.*s mm", NUM(first->d_lo), NUM(first->d_hi));
    else
        buf_fmt(&text, "%.*s mm", NUM(feature_size(f)));
    if (first->sweep < 350) buf_fmt(&text, " part-round (%d deg)", (int)first->sweep);
    if (first->concave) {
        if (f->core)
            buf_str(&text, S(" ring around a core"));
        else if (f->opens_lo && f->opens_hi)
            buf_str(&text, S(" through"));
        else if (f->opens_lo || f->opens_hi) {
            const char *way = name.len == 1 ? (f->opens_hi ? "+" : "-") : (f->opens_hi ? "along " : "against ");
            buf_fmt(&text, " blind, opens %s%.*s", way, STR_ARG(name));
        } else
            buf_str(&text, S(" closed at both ends"));
    }
    buf_fmt(&text, ", %.*s long", NUM(feature_hi(f) - feature_lo(f)));
    if (f->steps.len > 1) {
        if (name.len == 1)
            buf_fmt(&text, " (from the -%.*s end: ", STR_ARG(name));
        else
            buf_str(&text, S(" ("));
        for (size_t i = 0; i < f->steps.len; i++) {
            const Round *s = &f->steps.items[i];
            if (i) buf_str(&text, S(", then "));
            if (fabs(s->d_lo - s->d_hi) < 1e-6)
                buf_fmt(&text, "%.*s", NUM(s->d_lo));
            else
                buf_fmt(&text, "%.*s to %.*s", NUM(s->d_lo), NUM(s->d_hi));
            buf_fmt(&text, " mm for %.*s", NUM(s->hi - s->lo));
        }
        buf_char(&text, ')');
    }
    return buf_take(&text, a);
}

Str feature_place_text(Arena *a, const Feature *f) {
    const Round *first = &f->steps.items[0];
    Str name = axis_name(a, first->axis);
    double lo = feature_lo(f), hi = feature_hi(f);
    if (name.len > 1)
        return str_fmt(a, "from %.*s to %.*s", STR_ARG(at_text(a, feature_at(f, lo))),
                       STR_ARG(at_text(a, feature_at(f, hi))));
    int i = name.ptr[0] - 'X';
    const double foot[3] = {first->origin.x, first->origin.y, first->origin.z};
    Buf text = {};
    for (int j = 0; j < 3; j++)
        if (j != i) buf_fmt(&text, "%c=%.*s ", "xyz"[j], STR_ARG(num_text(a, foot[j], 2)));
    buf_fmt(&text, "%c=%.*s..%.*s", "xyz"[i], STR_ARG(num_text(a, lo, 2)), STR_ARG(num_text(a, hi, 2)));
    return buf_take(&text, a);
}

// ---- features -------------------------------------------------------------------------------------------------------

typedef struct Sorted {
    const Arc *arc; // while stacking
    Feature feature;
    Str text;
    double at[3];
    size_t order; // ties keep the order they had, as Python's sort does
} Sorted;
typedef LIST(Sorted) SortedList;

static int by_lo(const void *x, const void *y) {
    const Sorted *a = x, *b = y;
    if (a->arc->round.lo != b->arc->round.lo) return a->arc->round.lo < b->arc->round.lo ? -1 : 1;
    return a->order < b->order ? -1 : 1;
}

static int by_text_and_place(const void *x, const void *y) {
    const Sorted *a = x, *b = y;
    int c = str_cmp(a->text, b->text); // UTF-8 bytes sort as the code points do
    if (c) return c;
    for (int i = 0; i < 3; i++)
        if (a->at[i] != b->at[i]) return a->at[i] < b->at[i] ? -1 : 1;
    return a->order < b->order ? -1 : 1;
}

// Round surfaces end to end on one axis are one feature.
static void stack(Arena *a, const Arcs *rounds, const bool *kept, SortedList *found) {
    Sorted *sorted = NEW_N(a, Sorted, rounds->len + 1);
    size_t n = 0;
    for (size_t i = 0; i < rounds->len; i++)
        if (kept[i]) sorted[n] = (Sorted){.arc = rounds->items[i], .order = n}, n++;
    qsort(sorted, n, sizeof *sorted, by_lo);

    typedef LIST(Feature) Stacks;
    LIST(Stacks) lines = {};
    Index *seen = index_new(a, n);
    for (size_t i = 0; i < n; i++) {
        const Arc *arc = sorted[i].arc;
        struct {
            double line[6];
            int concave, full;
        } key;
        memset(&key, 0, sizeof key);
        memcpy(key.line, arc->line, sizeof key.line);
        key.concave = arc->round.concave;
        key.full = arc->round.full;
        Str bytes = str_dup(a, (Str){(const char *)&key, sizeof key});
        size_t at;
        if (!index_get(seen, bytes, &at)) {
            at = lines.len;
            index_put(seen, bytes, at);
            list_push(a, &lines, (Stacks){});
        }
        assert(lines.items); // a key was put together with its stacks
        Stacks *stacks = &lines.items[at];
        bool added = false;
        list_for(Feature, f, stacks) {
            if (fabs(feature_hi(f) - arc->round.lo) < 1e-3) {
                list_push(a, &f->steps, arc->round);
                added = true;
                break;
            }
        }
        if (!added) {
            Feature f = {};
            list_push(a, &f.steps, arc->round);
            list_push(a, stacks, f);
        }
    }
    list_for(Stacks, stacks, &lines) list_for(Feature, f, stacks) list_push(a, found, (Sorted){.feature = *f});
}

typedef struct Counted {
    int count;
    size_t order;
} Counted;

static int by_count(const void *x, const void *y) {
    const Counted *a = x, *b = y;
    if (a->count != b->count) return a->count > b->count ? -1 : 1;
    return a->order < b->order ? -1 : 1;
}

// The corners that are no feature, by radius, the twelve commonest.
static void corners_of(Arena *a, const Arcs *rounds, const bool *kept, Features *out) {
    LIST(Corner) counted = {};
    Index *seen = index_new(a, rounds->len);
    for (size_t i = 0; i < rounds->len; i++) {
        const Round *r = &rounds->items[i]->round;
        if (kept[i] || !(fabs(r->d_lo - r->d_hi) < 1e-6)) continue;
        Str name = str_fmt(a, "%s R%.*s", r->concave ? "inside" : "outside", NUM(r->d_lo / 2));
        size_t at;
        if (!index_get(seen, name, &at)) {
            at = counted.len;
            index_put(seen, name, at);
            list_push(a, &counted, (Corner){name, 0});
        }
        assert(counted.items);
        counted.items[at].count++;
    }
    Counted *sorted = NEW_N(a, Counted, counted.len + 1);
    for (size_t i = 0; i < counted.len; i++) sorted[i] = (Counted){counted.items[i].count, i};
    qsort(sorted, counted.len, sizeof *sorted, by_count);
    for (size_t i = 0; i < counted.len && i < 12; i++) list_push(a, &out->corners, counted.items[sorted[i].order]);
}

bool features_of(Arena *a, Occ s, Features *out, Err *err) {
    *out = (Features){};
    Arcs rounds = {};
    if (!rounds_of(a, s, &rounds, err)) return false;
    // A bore with a flat and the ends of a slot are not full circles, but a fit depends on them as on a hole.
    bool *kept = NEW_N(a, bool, rounds.len + 1);
    for (size_t i = 0; i < rounds.len; i++) {
        const Round *r = &rounds.items[i]->round;
        kept[i] = r->full || (r->concave && r->sweep >= 170 && r->d_lo == r->d_hi);
    }
    OccInside *inside = occ_inside(s);
    if (!inside) return kernel_failed(a, err);

    SortedList found = {};
    stack(a, &rounds, kept, &found);
    for (size_t i = 0; i < found.len; i++) {
        Sorted *it = &found.items[i];
        Feature *f = &it->feature;
        double lo = feature_lo(f), hi = feature_hi(f);
        if (f->steps.items[0].concave) {
            f->opens_lo = !occ_inside_has(inside, feature_at(f, lo - 0.01));
            f->opens_hi = !occ_inside_has(inside, feature_at(f, hi + 0.01));
            f->core = occ_inside_has(inside, feature_at(f, (lo + hi) / 2));
        }
        it->text = feature_shape_text(a, f);
        V at = feature_at(f, lo);
        it->at[0] = np_round3(at.x), it->at[1] = np_round3(at.y), it->at[2] = np_round3(at.z);
        it->order = i;
    }
    if (found.len) qsort(found.items, found.len, sizeof *found.items, by_text_and_place);

    int holes = 0, cylinders = 0;
    list_for(Sorted, it, &found) {
        Feature f = it->feature;
        bool concave = f.steps.items[0].concave;
        snprintf(f.id, sizeof f.id, "%c%d", concave ? 'H' : 'C', concave ? ++holes : ++cylinders);
        list_push(a, &out->found, f);
    }
    corners_of(a, &rounds, kept, out);
    return true;
}

Json feature_lines(Arena *a, const Features *found, char letter, int limit) {
    typedef struct Group {
        Str text;
        LIST(const Feature *) features;
    } Group;
    LIST(Group) groups = {};
    Index *seen = index_new(a, found->found.len);
    list_for(Feature, f, &found->found) {
        if (f->id[0] != letter) continue;
        Str text = feature_shape_text(a, f);
        size_t at;
        if (!index_get(seen, text, &at)) {
            at = groups.len;
            index_put(seen, text, at);
            list_push(a, &groups, (Group){.text = text});
        }
        assert(groups.items);
        list_push(a, &groups.items[at].features, f);
    }
    Json lines = json_arr();
    size_t most = (size_t)MAX(limit, 0);
    for (size_t g = 0; g < groups.len && g < most; g++) {
        const Group *group = &groups.items[g];
        size_t count = group->features.len;
        Buf line = {};
        if (count > 1) buf_fmt(&line, "%zu x ", count);
        buf_str(&line, group->text);
        buf_str(&line, S(": "));
        for (size_t i = 0; i < count && i < most; i++) {
            const Feature *f = group->features.items[i];
            if (i) buf_str(&line, S("; "));
            buf_fmt(&line, "%s ", f->id);
            buf_str(&line, feature_place_text(a, f));
        }
        if (count > most) buf_fmt(&line, "; and %zu more", count - most);
        json_push(a, &lines, json_from_str(buf_take(&line, a)));
    }
    if (groups.len > most) json_push(a, &lines, json_from_str(str_fmt(a, "and %zu more kinds", groups.len - most)));
    return lines;
}

Json corners_json(Arena *a, const Features *found) {
    Json out = json_obj();
    list_for(Corner, c, &found->corners) json_set_str(a, &out, c->name, json_from_i64(c->count));
    return out;
}
