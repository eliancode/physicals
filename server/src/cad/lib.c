// cad.h: shapes, solids, booleans, places, flat shapes, paths, flat to solid, and what can be known about them.
// Edges and faces are in select.c, labels and plans in plans.c. The words are for someone who never saw the kernel.
#include "cad/lib.h"
#include "base/os.h"
#include <math.h>
#include <stdio.h>

constexpr double HAIR_MM = 0.01; // holes reach this far above z = 0, so that cutting leaves no skin
constexpr int MAX_COPIES = 2000;

// Weak: main.c, build.c or a test may define them instead.
[[gnu::weak]] Arena *cad_arena;
[[gnu::weak]] void (*cad_failed)(CadAt at, Str message);
[[gnu::weak]] void (*cad_entered)(CadAt at, const char *function);
[[gnu::weak]] const char *cad_folder;

// ---- shared with select.c and plans.c -------------------------------------------------------------------------------
// The kernel's words without the name it gives its own call.
const char *lib_why(void) {
    const char *said = occ_error(), *colon = strstr(said, ": ");
    return colon ? colon + 2 : said;
}

Arena *lib_arena(void) {
    if (!cad_arena) cad_arena = arena_new();
    return cad_arena;
}

void cad_fail(CadAt at, const char *format, ...) {
    va_list args;
    va_start(args, format);
    Str message = str_vfmt(lib_arena(), format, args);
    va_end(args);
    if (cad_failed) cad_failed(at, message);
    fprintf(stderr, "%s:%d: %.*s\n", at.file ? at.file : "?", at.line, STR_ARG(message));
    exit(1);
}

void lib_enter(CadAt line, const char *function) {
    if (cad_entered) cad_entered(line, function);
}

static LIST(CadNode *) nodes;

Shape cad_put(CadNode node) {
    CadNode *kept = NEW(lib_arena(), CadNode);
    *kept = node;
    list_push(lib_arena(), &nodes, kept);
    return (Shape){(int)nodes.len};
}

const CadNode *cad_node(Shape s) {
    static const CadNode none = {.place = {{{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}}}};
    if (s.id == 0) return &none;
    if (s.id < 0 || (size_t)s.id > nodes.len) cad_fail((CadAt){"", 0}, "there is no shape %d", s.id);
    return nodes.items[s.id - 1];
}

const CadNode *lib_get(CadAt line, const char *fn, Shape s) {
    if (s.id < 0 || (size_t)s.id > nodes.len)
        cad_fail(line, "%s: this is not a shape; was the variable ever given one? An empty shape is `Shape s = {}`",
                 fn);
    return cad_node(s);
}

void lib_number(CadAt line, const char *fn, const char *what, double v) {
    if (!isfinite(v)) cad_fail(line, "%s: %s is %g, not a number; look for a division by zero", fn, what, v);
    if (fabs(v) > LIB_LARGEST_MM)
        cad_fail(line, "%s: %s is %g, which is out of range (lengths are in millimetres, angles in degrees)", fn, what,
                 v);
}

void lib_size(CadAt line, const char *fn, const char *what, double v) {
    lib_number(line, fn, what, v);
    if (v <= 0) cad_fail(line, "%s: %s is %g; it has to be more than 0", fn, what, v);
    if (v < LIB_SMALLEST_MM) cad_fail(line, "%s: %s is %g mm, too small to make", fn, what, v);
}

void lib_point(CadAt line, const char *fn, const char *what, V v) {
    lib_number(line, fn, what, v.x);
    lib_number(line, fn, what, v.y);
    lib_number(line, fn, what, v.z);
}

void lib_direction(CadAt line, const char *fn, const char *what, V v) {
    lib_point(line, fn, what, v);
    if (v_length(v) < LIB_NEAR_MM) cad_fail(line, "%s: %s is (0, 0, 0), which is no direction", fn, what);
}

const char *lib_point_text(V p) { return str_c(lib_arena(), at_text(lib_arena(), p)); }

int lib_subs(CadAt line, const char *fn, Occ s, OccKind kind, Occ **out) {
    int count = occ_subs(s, kind, out);
    if (count < 0) cad_fail(line, "%s: the geometry kernel could not read the shape (%s)", fn, occ_error());
    return count;
}

LibDim lib_dim(Occ s) {
    Occ *found;
    if (!s || occ_empty(s)) return LIB_EMPTY;
    if (occ_subs(s, OCC_SOLID, &found) > 0) return LIB_SOLID;
    if (occ_subs(s, OCC_FACE, &found) > 0) return LIB_FLAT;
    return occ_subs(s, OCC_EDGE, &found) > 0 ? LIB_LINE : LIB_EMPTY;
}

typedef LIST(Occ) Items;

static bool mat_same(Mat a, Mat b) {
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 4; j++)
            if (a.m[i][j] != b.m[i][j]) return false;
    return true;
}

static void leaves(CadAt line, const char *fn, Shape s, Mat outer, Items *out) {
    const CadNode *node = lib_get(line, fn, s);
    if (node->kind == CAD_EVERY || node->kind == CAD_PARTS)
        cad_fail(line, "%s: every() and parts() name parts for motion(), step() and such; they are not a shape", fn);
    if (node->kind == CAD_GROUP) {
        Mat place = mat_mul(outer, node->place);
        list_for(Shape, child, &node->children) leaves(line, fn, *child, place, out);
    } else if (node->occ) {
        Mat identity = mat_identity();
        bool moved = !mat_same(outer, identity);
        list_push(lib_arena(), out, moved ? occ_moved(node->occ, outer) : node->occ);
    }
}

Occ lib_occ(CadAt line, const char *fn, Shape s) {
    const CadNode *node = lib_get(line, fn, s);
    if (node->kind == CAD_PLAIN) return node->occ;
    Items items = {};
    leaves(line, fn, s, mat_identity(), &items);
    if (!items.len) return nullptr;
    Occ all = occ_compound(items.items, (int)items.len);
    if (!all) cad_fail(line, "%s: could not put the group together (%s)", fn, occ_error());
    return all;
}

Occ lib_one(CadAt line, const char *fn, Shape s, const char *instead) {
    if (lib_get(line, fn, s)->kind == CAD_GROUP) cad_fail(line, "%s: this is a group of parts; %s", fn, instead);
    return lib_occ(line, fn, s);
}

static Shape plain(CadAt line, Occ occ, Str name, Str color) {
    return cad_put(
        (CadNode){.kind = CAD_PLAIN, .occ = occ, .place = mat_identity(), .name = name, .color = color, .at = line});
}

Shape lib_made(CadAt line, const char *fn, Occ s) {
    if (!s) cad_fail(line, "%s: %s", fn, lib_why());
    if (occ_empty(s)) return (Shape){0};
    return plain(line, s, STR_NONE, STR_NONE);
}

Occ lib_checked(CadAt line, const char *fn, Occ s) {
    if (!s) cad_fail(line, "%s: %s", fn, lib_why());
    return s;
}

typedef struct Span {
    Bounds box;
    int index;
} Span;

static int by_left(const void *a, const void *b) {
    const Span *x = a, *y = b;
    if (x->box.min.x != y->box.min.x) return x->box.min.x < y->box.min.x ? -1 : 1;
    return x->index - y->index;
}

Occ lib_combine(CadAt line, const char *fn, const Occ *items, int count) {
    if (count == 0) return nullptr;
    if (count == 1) return items[0];
    Span *spans = NEW_N(lib_arena(), Span, (size_t)count);
    for (int i = 0; i < count; i++) {
        spans[i].index = i;
        if (!occ_bounds(items[i], &spans[i].box))
            cad_fail(line, "%s: could not measure the shape (%s)", fn, occ_error());
    }
    qsort(spans, (size_t)count, sizeof *spans, by_left);
    bool meet = false;
    for (int i = 0; i < count && !meet; i++) {
        const Bounds *a = &spans[i].box;
        for (int j = i + 1; j < count && spans[j].box.min.x <= a->max.x + LIB_NEAR_MM; j++) {
            const Bounds *b = &spans[j].box;
            if (b->min.y <= a->max.y + LIB_NEAR_MM && a->min.y <= b->max.y + LIB_NEAR_MM &&
                b->min.z <= a->max.z + LIB_NEAR_MM && a->min.z <= b->max.z + LIB_NEAR_MM) {
                meet = true;
                break;
            }
        }
    }
    return lib_checked(line, fn, meet ? occ_join(items, count) : occ_compound(items, count));
}

bool lib_face_normal(Occ face, V *out) {
    OccFace info;
    OccPoint point;
    if (!occ_face_info(face, &info) || info.type != OCC_PLANE) return false;
    if (!occ_face_at(face, (info.u0 + info.u1) / 2, (info.v0 + info.v1) / 2, &point)) return false;
    *out = v_unit(point.normal);
    return true;
}

// The kernel has no call that turns a face over and keeps it, so it is made again from its outlines, level, where
// faces look up, and put back.
Occ lib_facing(CadAt line, const char *fn, Occ face, V want) {
    V n;
    if (!lib_face_normal(face, &n) || v_dot(n, want) > 0) return face;
    Occ *wires;
    int count = lib_subs(line, fn, face, OCC_WIRE, &wires), outline = 0;
    double widest = -1;
    for (int i = 0; i < count; i++) {
        Bounds b;
        if (!occ_bounds(wires[i], &b)) continue;
        if (v_length(b.size) > widest) widest = v_length(b.size), outline = i;
    }
    V z = v_unit(want), x = fabs(z.z) > 0.999999 ? (V){1, 0, 0} : v_unit(v_cross((V){0, 0, 1}, z)), y = v_cross(z, x);
    Mat frame = {{{x.x, y.x, z.x, 0}, {x.y, y.y, z.y, 0}, {x.z, y.z, z.z, 0}}};
    Mat back = mat_inverse(frame);
    Occ outer = nullptr, *holes = NEW_N(lib_arena(), Occ, (size_t)count);
    int held = 0;
    for (int i = 0; i < count; i++) {
        Occ level = lib_checked(line, fn, occ_moved(wires[i], back));
        if (i == outline)
            outer = level;
        else
            holes[held++] = level;
    }
    Occ made = lib_checked(line, fn, occ_face(outer, holes, held));
    return lib_checked(line, fn, occ_moved(made, frame));
}

static Bounds measured(CadAt line, const char *fn, Occ s) {
    Bounds box;
    if (!occ_bounds(s, &box)) cad_fail(line, "%s: could not measure the shape (%s)", fn, occ_error());
    return box;
}

static const char *dim_name(LibDim dim) {
    return dim == LIB_SOLID ? "solid" : dim == LIB_FLAT ? "flat" : dim == LIB_LINE ? "only a line" : "empty";
}

// ---- solids ---------------------------------------------------------------------------------------------------------
Shape cad_box_(CadAt line, double x, double y, double z) {
    lib_enter(line, "box");
    lib_size(line, "box", "x", x);
    lib_size(line, "box", "y", y);
    lib_size(line, "box", "z", z);
    return lib_made(line, "box", occ_box((V){-x / 2, -y / 2, 0}, (V){x, y, z}));
}

Shape cad_block_(CadAt line, V from, V to) {
    lib_enter(line, "block");
    lib_point(line, "block", "a corner", from);
    lib_point(line, "block", "a corner", to);
    V min = {fmin(from.x, to.x), fmin(from.y, to.y), fmin(from.z, to.z)};
    V size = {fabs(to.x - from.x), fabs(to.y - from.y), fabs(to.z - from.z)};
    if (fmin(size.x, fmin(size.y, size.z)) < LIB_SMALLEST_MM)
        cad_fail(line, "block: the corners %s and %s share %s, so the box would be flat", lib_point_text(from),
                 lib_point_text(to),
                 size.x < LIB_SMALLEST_MM   ? "x"
                 : size.y < LIB_SMALLEST_MM ? "y"
                                            : "z");
    return lib_made(line, "block", occ_box(min, size));
}

static Occ cylinder_at(CadAt line, const char *fn, double r, double h, double z) {
    Occ made = lib_checked(line, fn, occ_cylinder(r, h));
    return z == 0 ? made : occ_moved(made, mat_move((V){0, 0, z}));
}

Shape cad_cylinder_(CadAt line, double r, double h) {
    lib_enter(line, "cylinder");
    lib_size(line, "cylinder", "r", r);
    lib_size(line, "cylinder", "h", h);
    return lib_made(line, "cylinder", occ_cylinder(r, h));
}

Shape cad_tube_(CadAt line, double r_outside, double r_inside, double h) {
    lib_enter(line, "tube");
    lib_size(line, "tube", "r_outside", r_outside);
    lib_size(line, "tube", "r_inside", r_inside);
    lib_size(line, "tube", "h", h);
    if (r_inside > r_outside - LIB_SMALLEST_MM)
        cad_fail(line, "tube: r_inside (%g) has to be smaller than r_outside (%g); the wall is the difference",
                 r_inside, r_outside);
    Occ outer = lib_checked(line, "tube", occ_cylinder(r_outside, h));
    Occ inner = lib_checked(line, "tube", occ_cylinder(r_inside, h));
    return lib_made(line, "tube", occ_cut(outer, &inner, 1));
}

Shape cad_cone_(CadAt line, double r_bottom, double r_top, double h) {
    lib_enter(line, "cone");
    lib_number(line, "cone", "r_bottom", r_bottom);
    lib_number(line, "cone", "r_top", r_top);
    lib_size(line, "cone", "h", h);
    if (r_bottom < 0 || r_top < 0) cad_fail(line, "cone: a radius cannot be negative (%g and %g)", r_bottom, r_top);
    if (fmax(r_bottom, r_top) < LIB_SMALLEST_MM) cad_fail(line, "cone: both radii are 0; one has to be more");
    if (fabs(r_bottom - r_top) < LIB_NEAR_MM) return lib_made(line, "cone", occ_cylinder(r_bottom, h));
    return lib_made(line, "cone", occ_cone(r_bottom, r_top, h));
}

Shape cad_sphere_(CadAt line, double r) {
    lib_enter(line, "sphere");
    lib_size(line, "sphere", "r", r);
    return lib_made(line, "sphere", occ_sphere(r));
}

Shape cad_torus_(CadAt line, double r_ring, double r_tube) {
    lib_enter(line, "torus");
    lib_size(line, "torus", "r_ring", r_ring);
    lib_size(line, "torus", "r_tube", r_tube);
    if (r_tube >= r_ring)
        cad_fail(line, "torus: r_tube (%g) has to be smaller than r_ring (%g), or the ring runs into itself", r_tube,
                 r_ring);
    return lib_made(line, "torus", occ_torus(r_ring, r_tube));
}

static void hole_sizes(CadAt line, const char *fn, double d, double depth) {
    lib_size(line, fn, "d", d);
    lib_size(line, fn, "depth", depth);
}

Shape cad_hole_(CadAt line, double d, double depth) {
    lib_enter(line, "hole");
    hole_sizes(line, "hole", d, depth);
    return lib_made(line, "hole", cylinder_at(line, "hole", d / 2, depth + HAIR_MM, -depth));
}

Shape cad_counterbore_(CadAt line, double d, double depth, double head_d, double head_depth) {
    lib_enter(line, "counterbore");
    hole_sizes(line, "counterbore", d, depth);
    lib_size(line, "counterbore", "head_d", head_d);
    lib_size(line, "counterbore", "head_depth", head_depth);
    if (head_d <= d) cad_fail(line, "counterbore: head_d (%g) has to be larger than the hole's d (%g)", head_d, d);
    if (head_depth >= depth)
        cad_fail(line, "counterbore: head_depth (%g) has to be less than the whole depth (%g)", head_depth, depth);
    Occ both[2] = {cylinder_at(line, "counterbore", d / 2, depth + HAIR_MM, -depth),
                   cylinder_at(line, "counterbore", head_d / 2, head_depth + HAIR_MM, -head_depth)};
    return lib_made(line, "counterbore", occ_join(both, 2));
}

Shape cad_countersink_(CadAt line, double d, double depth, double head_d) {
    lib_enter(line, "countersink");
    hole_sizes(line, "countersink", d, depth);
    lib_size(line, "countersink", "head_d", head_d);
    if (head_d <= d) cad_fail(line, "countersink: head_d (%g) has to be larger than the hole's d (%g)", head_d, d);
    double sink = (head_d - d) / 2; // 45 degrees each side: as deep as it is wider
    if (sink > depth + LIB_NEAR_MM)
        cad_fail(line, "countersink: a head of %g on a %g hole is %g deep, more than the depth %g", head_d, d, sink,
                 depth);
    Occ cone = lib_checked(line, "countersink", occ_cone(d / 2, head_d / 2 + HAIR_MM, sink + HAIR_MM));
    Occ both[2] = {occ_moved(cone, mat_move((V){0, 0, -sink})), nullptr};
    if (depth - sink < LIB_SMALLEST_MM) return lib_made(line, "countersink", both[0]);
    both[1] = cylinder_at(line, "countersink", d / 2, depth - sink, -depth);
    return lib_made(line, "countersink", occ_join(both, 2));
}

// ---- together -------------------------------------------------------------------------------------------------------
// The shapes of a list, each checked to be of the same kind as `*dim` (empty: the first one decides).
static void gather(CadAt line, const char *fn, Shape s, int number, LibDim *dim, Items *out) {
    Items found = {};
    leaves(line, fn, s, mat_identity(), &found);
    list_for(Occ, it, &found) {
        LibDim its = lib_dim(*it);
        if (its == LIB_EMPTY) continue;
        if (its == LIB_LINE)
            cad_fail(line, "%s: shape %d is only a line (from wire() or helix()); sweep() a flat shape along it first",
                     fn, number);
        if (*dim == LIB_EMPTY) *dim = its;
        if (its != *dim)
            cad_fail(line, "%s: shape %d is %s but the others are %s; extrude() the flat one first", fn, number,
                     dim_name(its), dim_name(*dim));
        list_push(lib_arena(), out, *it);
    }
}

static Shape joined(CadAt line, const char *fn, const Items *items) {
    if (!items->len) return (Shape){0};
    if (items->len == 1) return lib_made(line, fn, items->items[0]);
    return lib_made(line, fn, occ_join(items->items, (int)items->len));
}

Shape cad_join_(CadAt line, const Shape *list) {
    lib_enter(line, "join");
    LibDim dim = LIB_EMPTY;
    Items items = {};
    for (int i = 0; list[i].id != -1; i++) gather(line, "join", list[i], i + 1, &dim, &items);
    return joined(line, "join", &items);
}

static void check_array(CadAt line, const char *fn, const Shape *shapes, int count) {
    if (count < 0) cad_fail(line, "%s: count is %d", fn, count);
    if (count > 0 && !shapes) cad_fail(line, "%s: the array of shapes is null", fn);
}

Shape cad_join_all_(CadAt line, const Shape *shapes, int count) {
    lib_enter(line, "join_all");
    check_array(line, "join_all", shapes, count);
    LibDim dim = LIB_EMPTY;
    Items items = {};
    for (int i = 0; i < count; i++) gather(line, "join_all", shapes[i], i + 1, &dim, &items);
    return joined(line, "join_all", &items);
}

static Shape cut_shapes(CadAt line, const char *fn, Shape from, const Shape *list, int count) {
    Occ body = lib_occ(line, fn, from);
    LibDim dim = lib_dim(body);
    if (dim == LIB_EMPTY) cad_fail(line, "%s: the shape to cut from (the first one) is empty", fn);
    if (dim == LIB_LINE) cad_fail(line, "%s: the shape to cut from is only a line, which has nothing to cut", fn);
    Items tools = {};
    LibDim same = dim;
    for (int i = 0; i < count; i++) gather(line, fn, list[i], i + 2, &same, &tools);
    if (!tools.len) return lib_made(line, fn, body);
    return lib_made(line, fn, occ_cut(body, tools.items, (int)tools.len));
}

Shape cad_cut_(CadAt line, Shape from, const Shape *list) {
    lib_enter(line, "cut");
    int count = 0;
    while (list[count].id != -1) count++;
    return cut_shapes(line, "cut", from, list, count);
}

Shape cad_cut_all_(CadAt line, Shape from, const Shape *shapes, int count) {
    lib_enter(line, "cut_all");
    check_array(line, "cut_all", shapes, count);
    return cut_shapes(line, "cut_all", from, shapes, count);
}

Shape cad_common_(CadAt line, Shape a, Shape b) {
    lib_enter(line, "common");
    Occ first = lib_occ(line, "common", a), second = lib_occ(line, "common", b);
    LibDim one = lib_dim(first), two = lib_dim(second);
    if (one == LIB_EMPTY || two == LIB_EMPTY) return (Shape){0};
    if (one == LIB_LINE || two == LIB_LINE) cad_fail(line, "common: a line (wire() or helix()) has nothing to share");
    if (one != two)
        cad_fail(line, "common: one shape is %s and the other %s; extrude() the flat one first", dim_name(one),
                 dim_name(two));
    return lib_made(line, "common", occ_common(first, second));
}

Shape cad_half_(CadAt line, Shape s, V at, V toward) {
    lib_enter(line, "half");
    lib_point(line, "half", "at", at);
    lib_direction(line, "half", "toward", toward);
    Occ occ = lib_occ(line, "half", s);
    if (lib_dim(occ) == LIB_EMPTY) return (Shape){0};
    return lib_made(line, "half", occ_half(occ, at, v_unit(toward)));
}

// ---- places ---------------------------------------------------------------------------------------------------------
// Mirrored and scaled geometry is new. It is kept, so that copies of one part stay copies after the same operation.
typedef struct Changed {
    Occ from, to;
    Mat by;
} Changed;
static LIST(Changed) changed;

static Occ changed_geometry(CadAt line, const char *fn, Occ bare, Mat by) {
    list_for(Changed, c, &changed) {
        if (mat_same(c->by, by) && occ_partner(c->from, bare) && occ_reversed(c->from) == occ_reversed(bare))
            return c->to;
    }
    Occ made = lib_checked(line, fn, occ_transformed(bare, by));
    list_push(lib_arena(), &changed, (Changed){bare, made, by});
    return made;
}

// The kernel keeps a mirrored face looking the way it did seen from inside a solid. A flat shape on its own has to
// look the mirrored way, or extrude() would go the wrong way.
static Occ looking_mirrored(CadAt line, const char *fn, Occ was, Occ now, Mat by) {
    Occ *before, *after;
    int count = lib_subs(line, fn, was, OCC_FACE, &before);
    if (lib_subs(line, fn, now, OCC_FACE, &after) != count) return now;
    for (int i = 0; i < count; i++) {
        V n;
        if (lib_face_normal(before[i], &n)) after[i] = lib_facing(line, fn, after[i], mat_direction(by, n));
    }
    return count == 1 ? after[0] : lib_checked(line, fn, occ_compound(after, count));
}

// `by` is a mirror or a scale about the origin with a move after it, and `linear` the same without the move. `outer`
// is what the groups around the shape do to it.
static Shape reshaped(CadAt line, const char *fn, Shape s, Mat by, Mat linear, Mat back, Mat outer) {
    const CadNode *node = lib_get(line, fn, s);
    if (node->kind == CAD_EVERY || node->kind == CAD_PARTS)
        cad_fail(line, "%s: every() and parts() name parts for motion(), step() and such; they are not a shape", fn);
    CadNode out = *node;
    out.at = line;
    out.place = mat_identity();
    if (node->kind == CAD_GROUP) {
        out.children = (typeof(out.children)){};
        list_for(Shape, child, &node->children) list_push(
            lib_arena(), &out.children, reshaped(line, fn, *child, by, linear, back, mat_mul(outer, node->place)));
    } else if (node->occ) {
        Mat place = mat_mul(outer, occ_place(node->occ));
        Occ bare = changed_geometry(line, fn, occ_unplaced(node->occ), linear);
        out.occ = lib_checked(line, fn, occ_moved(bare, mat_mul(mat_mul(by, place), back)));
        if (lib_dim(node->occ) == LIB_FLAT)
            out.occ = looking_mirrored(line, fn, node->occ, out.occ, mat_mul(by, outer));
    } else {
        return s;
    }
    return cad_put(out);
}

static Shape placed(CadAt line, const char *fn, Shape s, Mat by) {
    const CadNode *node = lib_get(line, fn, s);
    if (node->kind == CAD_EVERY || node->kind == CAD_PARTS)
        cad_fail(line, "%s: every() and parts() name parts for motion(), step() and such; they are not a shape", fn);
    if (node->kind == CAD_PLAIN && !node->occ) return s;
    CadNode out = *node;
    out.at = line;
    if (node->kind == CAD_GROUP)
        out.place = mat_mul(by, node->place);
    else
        out.occ = lib_checked(line, fn, occ_moved(node->occ, by));
    return cad_put(out);
}

Shape cad_move_(CadAt line, Shape s, double x, double y, double z) {
    lib_enter(line, "move");
    lib_point(line, "move", "the way", (V){x, y, z});
    return placed(line, "move", s, mat_move((V){x, y, z}));
}

static Shape turned(CadAt line, const char *fn, Shape s, V at, V axis, double degrees) {
    lib_enter(line, fn);
    lib_point(line, fn, "at", at);
    lib_direction(line, fn, "axis", axis);
    lib_number(line, fn, "degrees", degrees);
    return placed(line, fn, s, mat_turn(at, axis, degrees));
}

Shape cad_turn_x_(CadAt line, Shape s, double degrees) {
    return turned(line, "turn_x", s, (V){0, 0, 0}, (V){1, 0, 0}, degrees);
}
Shape cad_turn_y_(CadAt line, Shape s, double degrees) {
    return turned(line, "turn_y", s, (V){0, 0, 0}, (V){0, 1, 0}, degrees);
}
Shape cad_turn_z_(CadAt line, Shape s, double degrees) {
    return turned(line, "turn_z", s, (V){0, 0, 0}, (V){0, 0, 1}, degrees);
}
Shape cad_turn_(CadAt line, Shape s, V at, V axis, double degrees) {
    return turned(line, "turn", s, at, axis, degrees);
}

Shape cad_mirror_(CadAt line, Shape s, V at, V normal) {
    lib_enter(line, "mirror");
    lib_point(line, "mirror", "at", at);
    lib_direction(line, "mirror", "normal", normal);
    V n = v_unit(normal);
    double c[3] = {n.x, n.y, n.z}, shift = 2 * v_dot(at, n);
    Mat linear = mat_identity();
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++) linear.m[i][j] -= 2 * c[i] * c[j];
    Mat by = linear;
    for (int i = 0; i < 3; i++) by.m[i][3] = shift * c[i];
    return reshaped(line, "mirror", s, by, linear, linear, mat_identity());
}

Shape cad_scale_(CadAt line, Shape s, double factor) {
    lib_enter(line, "scale");
    lib_number(line, "scale", "factor", factor);
    if (factor <= 0)
        cad_fail(line, "scale: factor is %g; it has to be more than 0 (mirror() makes a mirror image)", factor);
    if (factor < 1e-4 || factor > 1e4) cad_fail(line, "scale: a factor of %g is not a size anyone can print", factor);
    Mat by = mat_identity(), back = mat_identity();
    for (int i = 0; i < 3; i++) by.m[i][i] = factor, back.m[i][i] = 1 / factor;
    return reshaped(line, "scale", s, by, by, back, mat_identity());
}

Shape cad_centered_(CadAt line, Shape s) {
    lib_enter(line, "centered");
    Occ occ = lib_occ(line, "centered", s);
    if (lib_dim(occ) == LIB_EMPTY) return s;
    return placed(line, "centered", s, mat_move(v_scale(measured(line, "centered", occ).middle, -1)));
}

Shape cad_on_bed_(CadAt line, Shape s) {
    lib_enter(line, "on_bed");
    Occ occ = lib_occ(line, "on_bed", s);
    if (lib_dim(occ) == LIB_EMPTY) return s;
    return placed(line, "on_bed", s, mat_move((V){0, 0, -measured(line, "on_bed", occ).min.z}));
}

Shape cad_grid_(CadAt line, Shape s, int nx, int ny, double dx, double dy) {
    lib_enter(line, "grid");
    if (nx < 1 || ny < 1) cad_fail(line, "grid: %d by %d copies; both counts have to be at least 1", nx, ny);
    if (nx > MAX_COPIES || ny > MAX_COPIES || nx * ny > MAX_COPIES)
        cad_fail(line, "grid: %d by %d copies is more than %d", nx, ny, MAX_COPIES);
    lib_number(line, "grid", "dx", dx);
    lib_number(line, "grid", "dy", dy);
    if ((nx > 1 && fabs(dx) < LIB_NEAR_MM) || (ny > 1 && fabs(dy) < LIB_NEAR_MM))
        cad_fail(line, "grid: the step is 0, so the copies would all be in one place");
    Occ occ = lib_one(line, "grid", s, "put move()d copies of its parts into group() instead");
    if (lib_dim(occ) == LIB_EMPTY) return (Shape){0};
    Occ *copies = NEW_N(lib_arena(), Occ, (size_t)nx * (size_t)ny);
    int n = 0;
    for (int j = 0; j < ny; j++)
        for (int i = 0; i < nx; i++)
            copies[n++] = lib_checked(
                line, "grid", occ_moved(occ, mat_move((V){(i - (nx - 1) / 2.0) * dx, (j - (ny - 1) / 2.0) * dy, 0})));
    return lib_made(line, "grid", lib_combine(line, "grid", copies, n));
}

Shape cad_ring_(CadAt line, Shape s, int count) {
    lib_enter(line, "ring");
    if (count < 1 || count > MAX_COPIES) cad_fail(line, "ring: %d copies; from 1 to %d", count, MAX_COPIES);
    Occ occ = lib_one(line, "ring", s, "turn_z() copies of its parts and put them into group() instead");
    if (lib_dim(occ) == LIB_EMPTY) return (Shape){0};
    Occ *copies = NEW_N(lib_arena(), Occ, (size_t)count);
    for (int i = 0; i < count; i++)
        copies[i] = lib_checked(line, "ring", occ_moved(occ, mat_turn((V){0, 0, 0}, (V){0, 0, 1}, i * 360.0 / count)));
    return lib_made(line, "ring", lib_combine(line, "ring", copies, count));
}

// ---- changing flat shapes -------------------------------------------------------------------------------------------
// A flat shape, and nothing else.
static Occ flat_shape(CadAt line, const char *fn, Shape s) {
    Occ occ = lib_occ(line, fn, s);
    LibDim dim = lib_dim(occ);
    if (dim == LIB_EMPTY) cad_fail(line, "%s: the flat shape is empty", fn);
    if (dim == LIB_SOLID)
        cad_fail(
            line,
            "%s: this is a solid, not a flat shape; rect(), circle(), polygon() and fill() make flat shapes, and flat_of() takes one face off a solid",
            fn);
    if (dim == LIB_LINE) cad_fail(line, "%s: this is only a line; fill() the path to get the flat shape inside it", fn);
    return occ;
}

static int flat_faces(CadAt line, const char *fn, Shape s, Occ **faces) {
    return lib_subs(line, fn, flat_shape(line, fn, s), OCC_FACE, faces);
}

Shape cad_grow_(CadAt line, Shape s, double by) {
    lib_enter(line, "grow");
    lib_number(line, "grow", "by", by);
    Occ occ = lib_one(line, "grow", s, "grow each part before group()");
    LibDim dim = lib_dim(occ);
    if (dim == LIB_EMPTY) return (Shape){0};
    if (dim == LIB_LINE) cad_fail(line, "grow: a line has no sides to move; grow takes flat shapes and solids");
    if (fabs(by) < LIB_NEAR_MM) return lib_made(line, "grow", occ);
    const char *failed = by < 0 ? "shrink" : "grow";
    const char *why = by < 0 ? "; it may be half of the narrowest place or more" : "";
    Occ made = nullptr;
    if (dim == LIB_SOLID) {
        made = occ_offset(occ, by, nullptr, 0);
        if (!made) cad_fail(line, "grow: could not %s by %g mm: %s%s", failed, fabs(by), lib_why(), why);
    } else {
        // One face at a time: each grown face has to look the way the one it came from did.
        Occ *faces;
        int count = lib_subs(line, "grow", occ, OCC_FACE, &faces);
        Items out = {};
        for (int i = 0; i < count; i++) {
            V n;
            bool level = lib_face_normal(faces[i], &n);
            Occ one = occ_offset_flat(faces[i], by);
            if (!one) cad_fail(line, "grow: could not %s by %g mm: %s%s", failed, fabs(by), lib_why(), why);
            Occ *grown;
            int pieces = occ_empty(one) ? 0 : lib_subs(line, "grow", one, OCC_FACE, &grown);
            for (int k = 0; k < pieces; k++)
                list_push(lib_arena(), &out, level ? lib_facing(line, "grow", grown[k], n) : grown[k]);
        }
        made = lib_combine(line, "grow", out.items, (int)out.len);
    }
    if (!made || occ_empty(made)) cad_fail(line, "grow: shrinking by %g mm leaves nothing", -by);
    return lib_made(line, "grow", made);
}

static double shortest_edge(Occ s) {
    Occ *edges;
    double least = INFINITY;
    int count = occ_subs(s, OCC_EDGE, &edges);
    for (int i = 0; i < count; i++) least = fmin(least, occ_length(edges[i]));
    return least;
}

Shape cad_round_corners_(CadAt line, Shape flat, double r) {
    lib_enter(line, "round_corners");
    lib_size(line, "round_corners", "r", r);
    Occ occ = flat_shape(line, "round_corners", flat);
    Occ made = occ_round_corners(occ, r);
    if (!made || occ_empty(made))
        cad_fail(line, "round_corners: %g mm is too much for these corners (the shortest side is %.3g mm): %s", r,
                 shortest_edge(occ), lib_why());
    return lib_made(line, "round_corners", made);
}

static Shape stood(CadAt line, const char *fn, Shape s, Mat by) {
    lib_enter(line, fn);
    Occ occ = lib_one(line, fn, s, "turn it with turn_x() or turn_y()");
    if (lib_dim(occ) == LIB_SOLID)
        cad_fail(line, "%s: this stands up flat shapes; turn a solid with turn_x(), turn_y() or turn_z()", fn);
    return placed(line, fn, s, by);
}

Shape cad_stand_xz_(CadAt line, Shape flat) {
    return stood(line, "stand_xz", flat, (Mat){{{1, 0, 0, 0}, {0, 0, -1, 0}, {0, 1, 0, 0}}});
}
Shape cad_stand_yz_(CadAt line, Shape flat) {
    return stood(line, "stand_yz", flat, (Mat){{{0, 0, 1, 0}, {1, 0, 0, 0}, {0, 1, 0, 0}}});
}

// ---- from flat to solid ---------------------------------------------------------------------------------------------
static Shape extruded(CadAt line, const char *fn, Shape flat, double height, double degrees) {
    lib_number(line, fn, "height", height);
    if (fabs(height) < LIB_SMALLEST_MM) cad_fail(line, "%s: the height is %g, so there would be no solid", fn, height);
    Occ *faces;
    int count = flat_faces(line, fn, flat, &faces);
    V way = {0, 0, 0};
    Items out = {};
    for (int i = 0; i < count; i++) {
        V n;
        if (!lib_face_normal(faces[i], &n))
            cad_fail(line, "%s: the face is curved; only a flat one can be extruded", fn);
        if (i == 0) way = n;
        if (fabs(v_dot(way, n)) < 1 - 1e-9)
            cad_fail(
                line,
                "%s: these flat shapes lie in planes turned against each other; extrude them one at a time and join() the solids",
                fn);
        Occ one = occ_extrude(faces[i], v_scale(way, height), degrees);
        if (!one || occ_empty(one)) cad_fail(line, "%s: %s", fn, lib_why());
        list_push(lib_arena(), &out, one);
    }
    return lib_made(line, fn, lib_combine(line, fn, out.items, (int)out.len));
}

Shape cad_extrude_(CadAt line, Shape flat, double height) {
    lib_enter(line, "extrude");
    return extruded(line, "extrude", flat, height, 0);
}

Shape cad_extrude_taper_(CadAt line, Shape flat, double height, double degrees) {
    lib_enter(line, "extrude_taper");
    lib_number(line, "extrude_taper", "degrees", degrees);
    if (fabs(degrees) >= 89) cad_fail(line, "extrude_taper: degrees is %g; the walls can lean less than 89", degrees);
    return extruded(line, "extrude_taper", flat, height, degrees);
}

Shape cad_revolve_(CadAt line, Shape flat, V at, V axis, double degrees) {
    lib_enter(line, "revolve");
    lib_point(line, "revolve", "at", at);
    lib_direction(line, "revolve", "axis", axis);
    lib_number(line, "revolve", "degrees", degrees);
    if (fabs(degrees) < 1e-3 || fabs(degrees) > 360)
        cad_fail(line, "revolve: degrees is %g; turn by up to 360, either way", degrees);
    V along = v_unit(axis);
    if (degrees < 0) along = v_scale(along, -1), degrees = -degrees;
    Occ *faces;
    int count = flat_faces(line, "revolve", flat, &faces);
    Items out = {};
    for (int i = 0; i < count; i++) {
        V n;
        if (lib_face_normal(faces[i], &n) && fabs(v_dot(n, along)) > 0.999999)
            cad_fail(
                line,
                "revolve: the axis is square to the flat shape, so turning it sweeps out nothing; the axis has to lie in the plane of the outline (stand_xz() stands an outline up to turn about Z)");
        Occ one = occ_revolve(faces[i], at, along, degrees);
        if (!one || occ_empty(one)) cad_fail(line, "revolve: %s", lib_why());
        list_push(lib_arena(), &out, one);
    }
    return lib_made(line, "revolve", lib_combine(line, "revolve", out.items, (int)out.len));
}

Shape cad_loft_(CadAt line, const Shape *list) {
    lib_enter(line, "loft");
    Items faces = {};
    for (int i = 0; list[i].id != -1; i++) {
        Occ *found;
        int count = flat_faces(line, "loft", list[i], &found);
        if (count != 1) cad_fail(line, "loft: shape %d is %d separate flat shapes; it takes one outline", i + 1, count);
        list_push(lib_arena(), &faces, found[0]);
    }
    if (faces.len < 2) cad_fail(line, "loft: needs at least two flat shapes, one above the other");
    Occ made = occ_loft(faces.items, (int)faces.len);
    if (!made || occ_empty(made)) cad_fail(line, "loft: %s", lib_why());
    return lib_made(line, "loft", made);
}

Shape cad_sweep_(CadAt line, Shape flat, Shape along) {
    lib_enter(line, "sweep");
    Occ face = flat_shape(line, "sweep", flat);
    Occ way = lib_occ(line, "sweep", along);
    if (lib_dim(way) != LIB_LINE) cad_fail(line, "sweep: the second shape has to be a line: wire(path) or helix()");
    Occ made = occ_sweep(face, way);
    if (!made || occ_empty(made)) cad_fail(line, "sweep: %s", lib_why());
    return lib_made(line, "sweep", made);
}

// ---- knowing --------------------------------------------------------------------------------------------------------
Bounds cad_bounds_(CadAt line, Shape s) {
    lib_enter(line, "bounds");
    Occ occ = lib_occ(line, "bounds", s);
    if (lib_dim(occ) == LIB_EMPTY) cad_fail(line, "bounds: the shape is empty");
    return measured(line, "bounds", occ);
}

double cad_volume_(CadAt line, Shape s) {
    lib_enter(line, "volume");
    Occ occ = lib_occ(line, "volume", s);
    return lib_dim(occ) == LIB_SOLID ? occ_volume(occ) : 0;
}

double cad_area_(CadAt line, Shape s) {
    lib_enter(line, "area");
    Occ occ = lib_occ(line, "area", s);
    LibDim dim = lib_dim(occ);
    if (dim != LIB_FLAT) return dim == LIB_SOLID ? occ_area(occ) : 0;
    Occ *faces;
    int count = lib_subs(line, "area", occ, OCC_FACE, &faces);
    double sum = 0;
    for (int i = 0; i < count; i++) sum += fabs(occ_area(faces[i])); // the kernel counts a face looking down below 0
    return sum;
}

double cad_distance_(CadAt line, Shape a, Shape b) {
    lib_enter(line, "distance");
    Occ first = lib_occ(line, "distance", a), second = lib_occ(line, "distance", b);
    if (lib_dim(first) == LIB_EMPTY || lib_dim(second) == LIB_EMPTY)
        cad_fail(line, "distance: one of the shapes is empty");
    double d = occ_distance(first, second, nullptr, nullptr);
    if (d < 0) cad_fail(line, "distance: could not be worked out (%s)", occ_error());
    return d;
}

bool cad_contains_(CadAt line, Shape s, V point) {
    lib_enter(line, "contains");
    lib_point(line, "contains", "the point", point);
    Occ occ = lib_occ(line, "contains", s);
    if (lib_dim(occ) == LIB_EMPTY) return false;
    if (lib_dim(occ) != LIB_SOLID) cad_fail(line, "contains: only a solid has an inside");
    OccInside *inside = occ_inside(occ);
    if (!inside) cad_fail(line, "contains: the geometry kernel could not read the solid (%s)", occ_error());
    return occ_inside_has(inside, point);
}

static int solids_of(CadAt line, const char *fn, Shape s, Occ **out) {
    Occ occ = lib_occ(line, fn, s);
    return lib_dim(occ) == LIB_SOLID ? lib_subs(line, fn, occ, OCC_SOLID, out) : 0;
}

int cad_bodies_(CadAt line, Shape s) {
    lib_enter(line, "bodies");
    Occ *solids;
    return solids_of(line, "bodies", s, &solids);
}

Shape cad_body_(CadAt line, Shape s, int index) {
    lib_enter(line, "body");
    Occ *solids;
    int count = solids_of(line, "body", s, &solids);
    if (index < 0 || index >= count)
        cad_fail(line, "body: there is no body %d; the shape has %d, counted from 0", index, count);
    return lib_made(line, "body", solids[index]);
}

Shape cad_load_(CadAt line, const char *step_file) {
    lib_enter(line, "load");
    if (!step_file || !*step_file) cad_fail(line, "load: no file is named");
    Str name = str_from(step_file), ext = path_ext(name);
    if (!str_eq_nocase(ext, S("step")) && !str_eq_nocase(ext, S("stp")))
        cad_fail(line, "load: %s is not a STEP file; cad_build writes one next to each part's source", step_file);
    Str file = path_join(lib_arena(), str_from(cad_folder ? cad_folder : "."), name);
    if (!file_exists(file)) cad_fail(line, "load: there is no file %.*s", STR_ARG(file));
    Occ occ = occ_read_step(str_c(lib_arena(), file));
    if (!occ) cad_fail(line, "load: could not read %s (%s)", step_file, occ_error());
    if (lib_dim(occ) != LIB_SOLID) cad_fail(line, "load: %s contains no solid", step_file);
    return lib_made(line, "load", occ);
}

void cad_check_(CadAt line, bool ok, const char *message, ...) {
    lib_enter(line, "check");
    if (ok) return;
    if (!message) cad_fail(line, "check failed");
    va_list args;
    va_start(args, message);
    Str said = str_vfmt(lib_arena(), message, args);
    va_end(args);
    cad_fail(line, "%.*s", STR_ARG(said));
}
