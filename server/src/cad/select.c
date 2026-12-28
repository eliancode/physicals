// cad.h: choosing edges and faces, and what is done with a choice: fillet, chamfer, hollow, flat_of.
#include "cad/lib.h"
#include <math.h>

constexpr double IN_PLANE_MM = 1e-5;
constexpr double SAME_RADIUS_MM = 1e-4;
constexpr double PROBE_MM = 1e-4; // the radius of the little ball that stands for a point

typedef LIST(Occ) Items;

// What was chosen, and of which shape. `shape` is null for a choice nothing was ever put into.
typedef struct Choice {
    Occ shape;
    Items items;
} Choice;
typedef LIST(Choice *) Choices;

static Choices edge_choices, face_choices;

static const Choice *choice_of(CadAt line, const char *fn, const Choices *all, int id) {
    static const Choice nothing = {};
    if (id == 0) return &nothing;
    if (id < 0 || (size_t)id > all->len) cad_fail(line, "%s: this is not a choice of edges or faces", fn);
    return all->items[id - 1];
}

static int keep(Choices *all, Occ shape, Items items) {
    Choice *c = NEW(lib_arena(), Choice);
    *c = (Choice){shape, items};
    list_push(lib_arena(), all, c);
    return (int)all->len;
}

static const Choice *edges_in(CadAt line, const char *fn, Edges e) { return choice_of(line, fn, &edge_choices, e.id); }
static const Choice *faces_in(CadAt line, const char *fn, Faces f) { return choice_of(line, fn, &face_choices, f.id); }
static Edges edge_choice(Occ shape, Items items) { return (Edges){keep(&edge_choices, shape, items)}; }
static Faces face_choice(Occ shape, Items items) { return (Faces){keep(&face_choices, shape, items)}; }

// Whether each of a list is among others, by identity.
typedef struct Set {
    Index *keys;
    const Occ *items;
} Set;

static Str key_of(Occ s) {
    uint64_t *key = NEW(lib_arena(), uint64_t);
    *key = occ_key(s);
    return (Str){(const char *)key, sizeof *key};
}

static Set set_of(const Occ *items, size_t count) {
    Set set = {index_new(lib_arena(), count + 1), items};
    for (size_t i = 0; i < count; i++) index_put(set.keys, key_of(items[i]), i);
    return set;
}

static bool set_has(const Set *set, Occ s) {
    size_t at;
    return index_get(set->keys, key_of(s), &at) && occ_same(set->items[at], s);
}

static Edges all_edges(CadAt line, const char *fn, Shape s) {
    Occ occ = lib_one(line, fn, s, "choose edges on each part before group()");
    if (lib_dim(occ) == LIB_EMPTY) cad_fail(line, "%s: the shape is empty", fn);
    Occ *found;
    int count = lib_subs(line, fn, occ, OCC_EDGE, &found);
    Items items = {};
    for (int i = 0; i < count; i++) list_push(lib_arena(), &items, found[i]);
    return edge_choice(occ, items);
}

static Faces all_faces(CadAt line, const char *fn, Shape s) {
    Occ occ = lib_one(line, fn, s, "choose faces on each part before group()");
    if (lib_dim(occ) == LIB_EMPTY) cad_fail(line, "%s: the shape is empty", fn);
    Occ *found;
    int count = lib_subs(line, fn, occ, OCC_FACE, &found);
    Items items = {};
    for (int i = 0; i < count; i++) list_push(lib_arena(), &items, found[i]);
    return face_choice(occ, items);
}

// ---- what a shape has, for the message when nothing was chosen ------------------------------------------------------
typedef struct Radii {
    double r[8];
    int count, more;
} Radii;

static void radius_add(Radii *radii, double r) {
    for (int i = 0; i < radii->count; i++)
        if (fabs(radii->r[i] - r) < SAME_RADIUS_MM) return;
    if (radii->count < (int)COUNT_OF(radii->r))
        radii->r[radii->count++] = r;
    else
        radii->more++;
}

static void radii_text(Buf *out, const Radii *radii) {
    for (int i = 0; i < radii->count; i++) buf_fmt(out, "%s%.4g", i ? ", " : "", radii->r[i]);
    if (radii->more) buf_str(out, S(" and others"));
}

static const char *edge_summary(Occ shape) {
    Occ *edges;
    int count = occ_subs(shape, OCC_EDGE, &edges);
    int along[3] = {0}, slanted = 0, circles = 0, others = 0;
    Radii radii = {};
    for (int i = 0; i < count; i++) {
        OccEdge info;
        if (!occ_edge_info(edges[i], &info)) continue;
        if (info.type == OCC_LINE) {
            V d = v_unit(info.axis);
            if (fabs(d.x) > 1 - 1e-9)
                along[0]++;
            else if (fabs(d.y) > 1 - 1e-9)
                along[1]++;
            else if (fabs(d.z) > 1 - 1e-9)
                along[2]++;
            else
                slanted++;
        } else if (info.type == OCC_CIRCLE) {
            circles++;
            radius_add(&radii, info.r);
        } else {
            others++;
        }
    }
    Buf out = {};
    buf_fmt(&out, "%d edges: %d straight along X, %d along Y, %d along Z", MAX(count, 0), along[0], along[1], along[2]);
    if (slanted) buf_fmt(&out, ", %d straight and slanted", slanted);
    if (circles) {
        buf_fmt(&out, ", %d circles or arcs of radius ", circles);
        radii_text(&out, &radii);
    }
    if (others) buf_fmt(&out, ", %d other curves", others);
    return buf_take(&out, lib_arena()).ptr;
}

static const char *face_summary(Occ shape) {
    static const char *const ways[] = {"+X", "-X", "+Y", "-Y", "+Z", "-Z"};
    Occ *faces;
    int count = occ_subs(shape, OCC_FACE, &faces);
    int facing[6] = {0}, slanted = 0, cylinders = 0, others = 0;
    Radii radii = {};
    for (int i = 0; i < count; i++) {
        OccFace info;
        V n;
        if (lib_face_normal(faces[i], &n)) {
            double c[3] = {n.x, n.y, n.z};
            int way = -1;
            for (int k = 0; k < 3; k++)
                if (fabs(c[k]) > 1 - 1e-6) way = 2 * k + (c[k] < 0);
            if (way < 0)
                slanted++;
            else
                facing[way]++;
        } else if (occ_face_info(faces[i], &info) && info.type == OCC_CYLINDER) {
            cylinders++;
            radius_add(&radii, info.r);
        } else {
            others++;
        }
    }
    Buf out = {};
    buf_fmt(&out, "%d faces: flat ones facing", MAX(count, 0));
    for (int k = 0; k < 6; k++) buf_fmt(&out, "%s %s (%d)", k ? "," : "", ways[k], facing[k]);
    if (slanted) buf_fmt(&out, ", %d flat and slanted", slanted);
    if (cylinders) {
        buf_fmt(&out, ", %d cylinders of radius ", cylinders);
        radii_text(&out, &radii);
    }
    if (others) buf_fmt(&out, ", %d other curved ones", others);
    return buf_take(&out, lib_arena()).ptr;
}

// ---- edges ----------------------------------------------------------------------------------------------------------
Edges cad_edges_(CadAt line, Shape s) {
    lib_enter(line, "edges");
    return all_edges(line, "edges", s);
}

Edges cad_edges_of_(CadAt line, Faces f) {
    lib_enter(line, "edges_of");
    const Choice *from = faces_in(line, "edges_of", f);
    if (!from->shape) return (Edges){0};
    Items around = {};
    list_for(Occ, face, &from->items) {
        Occ *found;
        int count = lib_subs(line, "edges_of", *face, OCC_EDGE, &found);
        for (int i = 0; i < count; i++) list_push(lib_arena(), &around, found[i]);
    }
    Set wanted = set_of(around.items, around.len);
    Occ *all;
    int count = lib_subs(line, "edges_of", from->shape, OCC_EDGE, &all);
    Items items = {};
    for (int i = 0; i < count; i++)
        if (set_has(&wanted, all[i])) list_push(lib_arena(), &items, all[i]);
    return edge_choice(from->shape, items);
}

Edges cad_edges_along_(CadAt line, Edges e, V direction) {
    lib_enter(line, "edges_along");
    lib_direction(line, "edges_along", "direction", direction);
    const Choice *from = edges_in(line, "edges_along", e);
    V way = v_unit(direction);
    Items items = {};
    list_for(Occ, edge, &from->items) {
        OccEdge info;
        if (occ_edge_info(*edge, &info) && info.type == OCC_LINE && v_length(v_cross(v_unit(info.axis), way)) < 1e-6)
            list_push(lib_arena(), &items, *edge);
    }
    return edge_choice(from->shape, items);
}

static bool edge_in_plane(Occ edge, V at, V normal) {
    OccEdge info;
    if (!occ_edge_info(edge, &info)) return false;
    int samples = info.type == OCC_LINE ? 1 : 16;
    for (int i = 0; i <= samples; i++) {
        V p = occ_edge_at(edge, info.t0 + (info.t1 - info.t0) * i / samples);
        if (fabs(v_dot(v_sub(p, at), normal)) > IN_PLANE_MM) return false;
    }
    return true;
}

Edges cad_edges_on_(CadAt line, Edges e, V at, V normal) {
    lib_enter(line, "edges_on");
    lib_point(line, "edges_on", "at", at);
    lib_direction(line, "edges_on", "normal", normal);
    const Choice *from = edges_in(line, "edges_on", e);
    V n = v_unit(normal);
    Items items = {};
    list_for(Occ, edge, &from->items) if (edge_in_plane(*edge, at, n)) list_push(lib_arena(), &items, *edge);
    return edge_choice(from->shape, items);
}

Edges cad_edges_inside_(CadAt line, Edges e, V min, V max) {
    lib_enter(line, "edges_inside");
    lib_point(line, "edges_inside", "min", min);
    lib_point(line, "edges_inside", "max", max);
    const Choice *from = edges_in(line, "edges_inside", e);
    V low = {fmin(min.x, max.x) - IN_PLANE_MM, fmin(min.y, max.y) - IN_PLANE_MM, fmin(min.z, max.z) - IN_PLANE_MM};
    V high = {fmax(min.x, max.x) + IN_PLANE_MM, fmax(min.y, max.y) + IN_PLANE_MM, fmax(min.z, max.z) + IN_PLANE_MM};
    Items items = {};
    list_for(Occ, edge, &from->items) {
        Bounds b;
        if (!occ_bounds(*edge, &b)) continue;
        if (b.min.x >= low.x && b.min.y >= low.y && b.min.z >= low.z && b.max.x <= high.x && b.max.y <= high.y &&
            b.max.z <= high.z)
            list_push(lib_arena(), &items, *edge);
    }
    return edge_choice(from->shape, items);
}

Edges cad_edges_round_(CadAt line, Edges e, double r) {
    lib_enter(line, "edges_round");
    lib_number(line, "edges_round", "r", r);
    if (r < 0) cad_fail(line, "edges_round: r is %g; a radius, or 0 for every circle and arc", r);
    const Choice *from = edges_in(line, "edges_round", e);
    Items items = {};
    list_for(Occ, edge, &from->items) {
        OccEdge info;
        if (occ_edge_info(*edge, &info) && info.type == OCC_CIRCLE && (r == 0 || fabs(info.r - r) < SAME_RADIUS_MM))
            list_push(lib_arena(), &items, *edge);
    }
    return edge_choice(from->shape, items);
}

// The index of the item nearest to a point; the first of equals.
static size_t nearest(CadAt line, const char *fn, const Items *items, V point) {
    Occ ball = lib_checked(line, fn, occ_sphere(PROBE_MM));
    ball = lib_checked(line, fn, occ_moved(ball, mat_move(point)));
    size_t best = 0;
    double least = INFINITY;
    for (size_t i = 0; i < items->len; i++) {
        double d = occ_distance(items->items[i], ball, nullptr, nullptr);
        if (d >= 0 && d < least - 1e-9) least = d, best = i;
    }
    return best;
}

Edges cad_edges_near_(CadAt line, Edges e, V point) {
    lib_enter(line, "edges_near");
    lib_point(line, "edges_near", "point", point);
    const Choice *from = edges_in(line, "edges_near", e);
    Items items = {};
    if (from->items.len)
        list_push(lib_arena(), &items, from->items.items[nearest(line, "edges_near", &from->items, point)]);
    return edge_choice(from->shape, items);
}

// Two choices of one shape. A choice with nothing in it goes with any.
static Occ shared_shape(CadAt line, const char *fn, const Choice *a, const Choice *b) {
    if (!a->shape || (!a->items.len && b->shape)) return b->shape;
    if (b->shape && b->items.len && !occ_same(a->shape, b->shape))
        cad_fail(line, "%s: these were chosen on two different shapes; take both from the same one", fn);
    return a->shape;
}

static Items both(const Choice *a, const Choice *b) {
    Items items = {};
    list_for(Occ, it, &a->items) list_push(lib_arena(), &items, *it);
    Set had = set_of(a->items.items, a->items.len);
    list_for(Occ, it, &b->items) if (!set_has(&had, *it)) list_push(lib_arena(), &items, *it);
    return items;
}

Edges cad_edges_plus_(CadAt line, Edges a, Edges b) {
    lib_enter(line, "edges_plus");
    const Choice *first = edges_in(line, "edges_plus", a), *second = edges_in(line, "edges_plus", b);
    Occ shape = shared_shape(line, "edges_plus", first, second);
    return edge_choice(shape, both(first, second));
}

Edges cad_edges_minus_(CadAt line, Edges a, Edges b) {
    lib_enter(line, "edges_minus");
    const Choice *first = edges_in(line, "edges_minus", a), *second = edges_in(line, "edges_minus", b);
    shared_shape(line, "edges_minus", first, second);
    Set away = set_of(second->items.items, second->items.len);
    Items items = {};
    list_for(Occ, it, &first->items) if (!set_has(&away, *it)) list_push(lib_arena(), &items, *it);
    return edge_choice(first->shape, items);
}

int cad_edges_count_(CadAt line, Edges e) {
    lib_enter(line, "edges_count");
    return (int)edges_in(line, "edges_count", e)->items.len;
}

// ---- faces ----------------------------------------------------------------------------------------------------------
Faces cad_faces_(CadAt line, Shape s) {
    lib_enter(line, "faces");
    return all_faces(line, "faces", s);
}

Faces cad_faces_facing_(CadAt line, Faces f, V direction) {
    lib_enter(line, "faces_facing");
    lib_direction(line, "faces_facing", "direction", direction);
    const Choice *from = faces_in(line, "faces_facing", f);
    V way = v_unit(direction);
    Items items = {};
    list_for(Occ, face, &from->items) {
        V n;
        if (lib_face_normal(*face, &n) && v_dot(n, way) > 1 - 1e-6) list_push(lib_arena(), &items, *face);
    }
    return face_choice(from->shape, items);
}

Faces cad_faces_on_(CadAt line, Faces f, V at, V normal) {
    lib_enter(line, "faces_on");
    lib_point(line, "faces_on", "at", at);
    lib_direction(line, "faces_on", "normal", normal);
    const Choice *from = faces_in(line, "faces_on", f);
    V way = v_unit(normal);
    Items items = {};
    list_for(Occ, face, &from->items) {
        V n;
        OccFace info;
        if (lib_face_normal(*face, &n) && fabs(v_dot(n, way)) > 1 - 1e-6 && occ_face_info(*face, &info) &&
            fabs(v_dot(v_sub(info.origin, at), way)) < IN_PLANE_MM)
            list_push(lib_arena(), &items, *face);
    }
    return face_choice(from->shape, items);
}

Faces cad_faces_near_(CadAt line, Faces f, V point) {
    lib_enter(line, "faces_near");
    lib_point(line, "faces_near", "point", point);
    const Choice *from = faces_in(line, "faces_near", f);
    Items items = {};
    if (from->items.len)
        list_push(lib_arena(), &items, from->items.items[nearest(line, "faces_near", &from->items, point)]);
    return face_choice(from->shape, items);
}

Faces cad_faces_plus_(CadAt line, Faces a, Faces b) {
    lib_enter(line, "faces_plus");
    const Choice *first = faces_in(line, "faces_plus", a), *second = faces_in(line, "faces_plus", b);
    Occ shape = shared_shape(line, "faces_plus", first, second);
    return face_choice(shape, both(first, second));
}

int cad_faces_count_(CadAt line, Faces f) {
    lib_enter(line, "faces_count");
    return (int)faces_in(line, "faces_count", f)->items.len;
}

Shape cad_flat_of_(CadAt line, Faces f) {
    lib_enter(line, "flat_of");
    const Choice *from = faces_in(line, "flat_of", f);
    if (!from->items.len)
        cad_fail(line, "flat_of: no face was chosen%s%s", from->shape ? ". The shape has " : "",
                 from->shape ? face_summary(from->shape) : "");
    if (from->items.len > 1)
        cad_fail(line, "flat_of: %zu faces are chosen; narrow it down to one, e.g. with faces_near()", from->items.len);
    V n;
    if (!lib_face_normal(from->items.items[0], &n))
        cad_fail(line, "flat_of: this face is curved; only a flat one can be a flat shape");
    return lib_made(line, "flat_of", from->items.items[0]);
}

// ---- rounding and hollowing -----------------------------------------------------------------------------------------
// The shortest edge that ends where one of the chosen edges does.
static double shortest_neighbour(Occ shape, const Items *chosen) {
    Occ *all;
    int count = occ_subs(shape, OCC_EDGE, &all);
    Set picked = set_of(chosen->items, chosen->len);
    double least = INFINITY;
    for (int i = 0; i < count; i++) {
        OccEdge other;
        if (set_has(&picked, all[i]) || !occ_edge_info(all[i], &other) || other.length >= least) continue;
        list_for(Occ, edge, chosen) {
            OccEdge mine;
            if (!occ_edge_info(*edge, &mine)) continue;
            if (v_length(v_sub(mine.start, other.start)) < 1e-6 || v_length(v_sub(mine.start, other.end)) < 1e-6 ||
                v_length(v_sub(mine.end, other.start)) < 1e-6 || v_length(v_sub(mine.end, other.end)) < 1e-6) {
                least = other.length;
                break;
            }
        }
    }
    return least;
}

static Shape edged(CadAt line, const char *fn, Shape s, Edges e, double size, bool round) {
    lib_enter(line, fn);
    lib_size(line, fn, round ? "r" : "size", size);
    Occ occ = lib_one(line, fn, s, round ? "fillet each part before group()" : "chamfer each part before group()");
    LibDim dim = lib_dim(occ);
    if (dim == LIB_FLAT)
        cad_fail(line, "%s: this is a flat shape; %s", fn,
                 round ? "use round_corners()" : "chamfer the solid after extrude()");
    if (dim != LIB_SOLID) cad_fail(line, "%s: only a solid has edges to work on", fn);
    const Choice *chosen = edges_in(line, fn, e);
    if (!chosen->items.len)
        cad_fail(line, "%s: no edge was chosen. The shape has %s. edges_count() shows what a choice left", fn,
                 edge_summary(occ));
    Occ *all;
    int count = lib_subs(line, fn, occ, OCC_EDGE, &all);
    Set own = set_of(all, (size_t)count);
    list_for(Occ, edge, &chosen->items) if (!set_has(&own, *edge)) cad_fail(
        line,
        "%s: these edges are not of this shape; take edges() from the very shape given to %s(), after its moves and cuts",
        fn, fn);
    Occ made = round ? occ_fillet(occ, chosen->items.items, (int)chosen->items.len, size)
                     : occ_chamfer(occ, chosen->items.items, (int)chosen->items.len, size);
    if (!made || occ_empty(made) || !occ_valid(made) || occ_volume(made) <= 0) {
        double neighbour = shortest_neighbour(occ, &chosen->items);
        Str beside = isfinite(neighbour)
                         ? str_fmt(lib_arena(), "; the shortest edge next to them is %.3g mm", neighbour)
                         : S("");
        cad_fail(line,
                 "%s: %g mm is too much for one of these %zu edges%.*s. Use a smaller %s, or take fewer edges at once",
                 fn, size, chosen->items.len, STR_ARG(beside), round ? "radius" : "size");
    }
    return lib_made(line, fn, made);
}

Shape cad_fillet_(CadAt line, Shape s, Edges e, double r) { return edged(line, "fillet", s, e, r, true); }
Shape cad_chamfer_(CadAt line, Shape s, Edges e, double size) { return edged(line, "chamfer", s, e, size, false); }

Shape cad_hollow_(CadAt line, Shape s, Faces open, double wall) {
    lib_enter(line, "hollow");
    lib_size(line, "hollow", "wall", wall);
    Occ occ = lib_one(line, "hollow", s, "hollow each part before group()");
    if (lib_dim(occ) != LIB_SOLID) cad_fail(line, "hollow: only a solid can be hollowed");
    const Choice *chosen = faces_in(line, "hollow", open);
    if (!chosen->items.len)
        cad_fail(line, "hollow: no face was chosen to leave open. The shape has %s", face_summary(occ));
    Occ *all;
    int count = lib_subs(line, "hollow", occ, OCC_FACE, &all);
    Set own = set_of(all, (size_t)count);
    list_for(Occ, face, &chosen->items) if (!set_has(&own, *face))
        cad_fail(line, "hollow: these faces are not of this shape; take faces() from the very shape given to hollow()");
    Occ made = occ_offset(occ, -wall, chosen->items.items, (int)chosen->items.len);
    if (!made || occ_empty(made)) {
        Bounds b = {};
        occ_bounds(occ, &b);
        cad_fail(line, "hollow: walls of %g mm do not work on this shape (%.3g x %.3g x %.3g): %s", wall, b.size.x,
                 b.size.y, b.size.z, lib_why());
    }
    return lib_made(line, "hollow", made);
}
