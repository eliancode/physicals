// cad.h: flat shapes, outlines from points and paths, and the lines to sweep along.
#include "base/os.h"
#include "cad/lib.h"
#include <math.h>

constexpr int MAX_POINTS = 5000;

typedef LIST(Occ) Items;

// ---- flat shapes ----------------------------------------------------------------------------------------------------
typedef struct Outline {
    CadAt line;
    const char *fn;
    V start, at;
    Items edges;
} Outline;

static Outline outline_from(CadAt line, const char *fn, V start) {
    return (Outline){.line = line, .fn = fn, .start = start, .at = start};
}

static void side_to(Outline *o, V to) {
    if (v_length(v_sub(to, o->at)) < LIB_NEAR_MM) return;
    list_push(lib_arena(), &o->edges, lib_checked(o->line, o->fn, occ_line(o->at, to)));
    o->at = to;
}

static void bend_to(Outline *o, V through, V to) {
    list_push(lib_arena(), &o->edges, lib_checked(o->line, o->fn, occ_arc(o->at, through, to)));
    o->at = to;
}

static Occ face_of(CadAt line, const char *fn, const Items *edges) {
    Occ wire = lib_checked(line, fn, occ_wire(edges->items, (int)edges->len));
    return lib_checked(line, fn, occ_face(wire, nullptr, 0));
}

static Occ rect_face(CadAt line, const char *fn, double x, double y, double r) {
    double w = x / 2, h = y / 2;
    Outline o = outline_from(line, fn, (V){-w + r, -h, 0});
    double d = r * (1 - M_SQRT1_2); // from a corner to the middle of its arc
    side_to(&o, (V){w - r, -h, 0});
    if (r > 0) bend_to(&o, (V){w - d, -h + d, 0}, (V){w, -h + r, 0});
    side_to(&o, (V){w, h - r, 0});
    if (r > 0) bend_to(&o, (V){w - d, h - d, 0}, (V){w - r, h, 0});
    side_to(&o, (V){-w + r, h, 0});
    if (r > 0) bend_to(&o, (V){-w + d, h - d, 0}, (V){-w, h - r, 0});
    side_to(&o, (V){-w, -h + r, 0});
    if (r > 0) bend_to(&o, (V){-w + d, -h + d, 0}, (V){-w + r, -h, 0});
    return face_of(line, fn, &o.edges);
}

static double corner_radius(CadAt line, const char *fn, double x, double y, double r) {
    lib_number(line, fn, "r", r);
    if (r < 0) cad_fail(line, "%s: r is %g; a corner radius is 0 or more", fn, r);
    double most = fmin(x, y) / 2;
    if (r > most + LIB_NEAR_MM) cad_fail(line, "%s: r is %g, but %g x %g has room for %g at most", fn, r, x, y, most);
    return r < LIB_SMALLEST_MM ? 0 : fmin(r, most);
}

Shape cad_rect_(CadAt line, double x, double y) {
    lib_enter(line, "rect");
    lib_size(line, "rect", "x", x);
    lib_size(line, "rect", "y", y);
    return lib_made(line, "rect", rect_face(line, "rect", x, y, 0));
}

Shape cad_rounded_rect_(CadAt line, double x, double y, double r) {
    lib_enter(line, "rounded_rect");
    lib_size(line, "rounded_rect", "x", x);
    lib_size(line, "rounded_rect", "y", y);
    r = corner_radius(line, "rounded_rect", x, y, r);
    return lib_made(line, "rounded_rect", rect_face(line, "rounded_rect", x, y, r));
}

Shape cad_rounded_box_(CadAt line, double x, double y, double z, double r) {
    lib_enter(line, "rounded_box");
    lib_size(line, "rounded_box", "x", x);
    lib_size(line, "rounded_box", "y", y);
    lib_size(line, "rounded_box", "z", z);
    r = corner_radius(line, "rounded_box", x, y, r);
    if (r == 0) return lib_made(line, "rounded_box", occ_box((V){-x / 2, -y / 2, 0}, (V){x, y, z}));
    Occ face = rect_face(line, "rounded_box", x, y, r);
    return lib_made(line, "rounded_box", occ_extrude(face, (V){0, 0, z}, 0));
}

static Occ ellipse_face(CadAt line, const char *fn, double rx, double ry) {
    Items edges = {};
    list_push(lib_arena(), &edges,
              lib_checked(line, fn, occ_ellipse_arc((V){0, 0, 0}, (V){0, 0, 1}, (V){1, 0, 0}, rx, ry, 0, 360)));
    return face_of(line, fn, &edges);
}

Shape cad_circle_(CadAt line, double r) {
    lib_enter(line, "circle");
    lib_size(line, "circle", "r", r);
    return lib_made(line, "circle", ellipse_face(line, "circle", r, r));
}

Shape cad_ellipse_(CadAt line, double rx, double ry) {
    lib_enter(line, "ellipse");
    lib_size(line, "ellipse", "rx", rx);
    lib_size(line, "ellipse", "ry", ry);
    return lib_made(line, "ellipse", ellipse_face(line, "ellipse", rx, ry));
}

Shape cad_slot_(CadAt line, double length, double width) {
    lib_enter(line, "slot");
    lib_size(line, "slot", "length", length);
    lib_size(line, "slot", "width", width);
    if (length < width - LIB_NEAR_MM)
        cad_fail(line, "slot: length (%g) includes the round ends, so it cannot be less than width (%g)", length,
                 width);
    if (length - width < LIB_SMALLEST_MM)
        return lib_made(line, "slot", ellipse_face(line, "slot", width / 2, width / 2));
    double r = width / 2, c = length / 2 - r;
    Outline o = outline_from(line, "slot", (V){-c, -r, 0});
    side_to(&o, (V){c, -r, 0});
    bend_to(&o, (V){c + r, 0, 0}, (V){c, r, 0});
    side_to(&o, (V){-c, r, 0});
    bend_to(&o, (V){-c - r, 0, 0}, (V){-c, -r, 0});
    return lib_made(line, "slot", face_of(line, "slot", &o.edges));
}

Shape cad_ngon_(CadAt line, int sides, double r) {
    lib_enter(line, "ngon");
    if (sides < 3 || sides > 1000) cad_fail(line, "ngon: %d sides; from 3 to 1000 (circle() for round)", sides);
    lib_size(line, "ngon", "r", r);
    Outline o = outline_from(line, "ngon", (V){r, 0, 0});
    for (int i = 1; i <= sides; i++) {
        double angle = i == sides ? 0 : i * 2 * M_PI / sides;
        side_to(&o, (V){r * cos(angle), r * sin(angle), 0});
    }
    return lib_made(line, "ngon", face_of(line, "ngon", &o.edges));
}

// ---- outlines from points and paths ---------------------------------------------------------------------------------
// The normal of the plane all the points lie in. False when they are in a line, or not all in one plane (*flat false).
static bool plane_of(const V *points, size_t count, V *normal, bool *flat) {
    V origin = points[0];
    size_t far = 0;
    for (size_t i = 1; i < count; i++)
        if (v_length(v_sub(points[i], origin)) > v_length(v_sub(points[far], origin))) far = i;
    V along = v_sub(points[far], origin);
    double size = v_length(along), off = 0;
    V best = {0, 0, 0};
    *flat = true;
    for (size_t i = 1; i < count; i++) {
        V n = v_cross(v_unit(along), v_sub(points[i], origin));
        if (v_length(n) > off) off = v_length(n), best = n;
    }
    if (size < LIB_SMALLEST_MM || off < LIB_SMALLEST_MM) return false;
    *normal = v_unit(best);
    for (size_t i = 0; i < count; i++)
        if (fabs(v_dot(v_sub(points[i], origin), *normal)) > 1e-6 * fmax(1, size)) return *flat = false;
    return true;
}

// An upright outline looks where stand_xz() and stand_yz() would have it look: toward -Y, or +X when its normal has
// no Y in it.
static Occ upright_as_stood(CadAt line, const char *fn, Occ face) {
    V n;
    if (!lib_face_normal(face, &n) || fabs(n.z) > 1e-6) return face;
    bool as_stood = fabs(n.y) > 1e-6 ? n.y < 0 : n.x > 0;
    return as_stood ? face : lib_facing(line, fn, face, v_scale(n, -1));
}

typedef struct P2 {
    double x, y;
} P2;

static double side_of(P2 a, P2 b, P2 p) {
    double length = hypot(b.x - a.x, b.y - a.y);
    double d = ((b.x - a.x) * (p.y - a.y) - (b.y - a.y) * (p.x - a.x)) / length;
    return fabs(d) < LIB_NEAR_MM ? 0 : d;
}

static bool between(P2 a, P2 b, P2 p) {
    return p.x >= fmin(a.x, b.x) - LIB_NEAR_MM && p.x <= fmax(a.x, b.x) + LIB_NEAR_MM &&
           p.y >= fmin(a.y, b.y) - LIB_NEAR_MM && p.y <= fmax(a.y, b.y) + LIB_NEAR_MM;
}

static bool sides_meet(P2 a, P2 b, P2 c, P2 d) {
    double s1 = side_of(a, b, c), s2 = side_of(a, b, d), s3 = side_of(c, d, a), s4 = side_of(c, d, b);
    if (s1 * s2 < 0 && s3 * s4 < 0) return true;
    return (s1 == 0 && between(a, b, c)) || (s2 == 0 && between(a, b, d)) || (s3 == 0 && between(c, d, a)) ||
           (s4 == 0 && between(c, d, b));
}

Shape cad_polygon_(CadAt line, const V *items) {
    lib_enter(line, "polygon");
    LIST(V) points = {};
    for (int i = 0; items[i].x != -0x1p1023; i++) {
        lib_point(line, "polygon", "a corner", items[i]);
        if (points.len && v_length(v_sub(items[i], points.items[points.len - 1])) < LIB_NEAR_MM) continue;
        if ((int)points.len == MAX_POINTS) cad_fail(line, "polygon: more than %d corners", MAX_POINTS);
        list_push(lib_arena(), &points, items[i]);
    }
    if (points.len > 1 && v_length(v_sub(points.items[0], points.items[points.len - 1])) < LIB_NEAR_MM) points.len--;
    size_t n = points.len;
    if (n < 3) cad_fail(line, "polygon: needs at least 3 different corners, and has %zu", n);
    V normal;
    bool flat;
    if (!plane_of(points.items, n, &normal, &flat))
        cad_fail(line,
                 flat ? "polygon: all the corners are in one line" : "polygon: the corners are not all in one plane");

    V u = v_unit(v_cross(fabs(normal.z) < 0.9 ? (V){0, 0, 1} : (V){1, 0, 0}, normal)), w = v_cross(normal, u);
    P2 *at = NEW_N(lib_arena(), P2, n);
    for (size_t i = 0; i < n; i++) at[i] = (P2){v_dot(points.items[i], u), v_dot(points.items[i], w)};
    for (size_t i = 0; i < n; i++) {
        for (size_t j = i + 1; j < n; j++) {
            P2 a = at[i], b = at[(i + 1) % n], c = at[j], d = at[(j + 1) % n];
            bool cross;
            if (j == i + 1) // neighbours share b = c; they only clash when one folds back along the other
                cross = side_of(a, b, d) == 0 && (between(a, b, d) || between(c, d, a));
            else if (i == 0 && j == n - 1)
                cross = side_of(c, d, b) == 0 && (between(c, d, b) || between(a, b, c));
            else
                cross = sides_meet(a, b, c, d);
            if (cross)
                cad_fail(
                    line,
                    "polygon: the outline crosses or touches itself: the side from %s to %s meets the side from %s to %s; give the corners in order around the shape",
                    lib_point_text(points.items[i]), lib_point_text(points.items[(i + 1) % n]),
                    lib_point_text(points.items[j]), lib_point_text(points.items[(j + 1) % n]));
        }
    }
    Outline o = outline_from(line, "polygon", points.items[0]);
    for (size_t i = 1; i <= n; i++) side_to(&o, points.items[i % n]);
    Occ face = face_of(line, "polygon", &o.edges);
    return lib_made(line, "polygon", upright_as_stood(line, "polygon", face));
}

// The sans serif where the usual systems have it. Null leaves the search to the kernel, which finds nothing on some.
static const char *system_sans(void) {
    static const char *const places[] = {
        "/usr/share/fonts/liberation/LiberationSans-Regular.ttf",
        "/usr/share/fonts/truetype/liberation/LiberationSans-Regular.ttf",
        "/usr/share/fonts/truetype/liberation2/LiberationSans-Regular.ttf",
        "/usr/share/fonts/liberation-sans/LiberationSans-Regular.ttf",
        "/usr/share/fonts/liberation-sans-fonts/LiberationSans-Regular.ttf",
        "/usr/share/fonts/TTF/DejaVuSans.ttf",
        "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
        "/usr/share/fonts/dejavu-sans-fonts/DejaVuSans.ttf",
        "/usr/share/fonts/noto/NotoSans-Regular.ttf",
        "/System/Library/Fonts/Supplemental/Arial.ttf",
        "C:/Windows/Fonts/arial.ttf",
    };
    for (size_t i = 0; i < COUNT_OF(places); i++)
        if (file_exists(str_from(places[i]))) return places[i];
    return nullptr;
}

Shape cad_text_(CadAt line, const char *words, double size, const char *font) {
    lib_enter(line, "text");
    if (!words || !str_trim(str_from(words)).len) cad_fail(line, "text: there is nothing to write");
    if (!utf8_valid(str_from(words))) cad_fail(line, "text: the words are not valid UTF-8");
    if (strlen(words) > 500) cad_fail(line, "text: more than 500 bytes of words; write it in pieces");
    lib_size(line, "text", "size", size);
    if (font) {
        Str file = path_join(lib_arena(), str_from(cad_folder ? cad_folder : "."), str_from(font));
        if (!file_exists(file))
            cad_fail(line, "text: there is no font file %.*s; give the path of a .ttf file, or null for the usual one",
                     STR_ARG(file));
        font = str_c(lib_arena(), file);
    } else {
        font = system_sans();
    }
    Occ letters = occ_text(words, size, font);
    if (!letters) cad_fail(line, "text: could not draw \"%s\" (%s)", words, occ_error());
    if (occ_empty(letters)) cad_fail(line, "text: the font draws nothing for \"%s\"", words);
    Bounds box;
    if (!occ_bounds(letters, &box)) cad_fail(line, "text: could not measure the letters (%s)", lib_why());
    return lib_made(line, "text", occ_moved(letters, mat_move((V){-box.middle.x, -box.middle.y, 0})));
}

// ---- paths ----------------------------------------------------------------------------------------------------------
typedef struct PathData {
    V start, at;
    Items edges;
    LIST(V) points; // every point given, for the plane it lies in
    bool curved;
} PathData;
static LIST(PathData *) paths;

Path cad_path_(CadAt line, V start) {
    lib_enter(line, "path");
    lib_point(line, "path", "the start", start);
    PathData *p = NEW(lib_arena(), PathData);
    p->start = p->at = start;
    list_push(lib_arena(), &p->points, start);
    list_push(lib_arena(), &paths, p);
    return (Path){(int)paths.len};
}

static PathData *path_of(CadAt line, const char *fn, Path p) {
    if (p.id < 1 || (size_t)p.id > paths.len) cad_fail(line, "%s: this path was never started; use path(start)", fn);
    return paths.items[p.id - 1];
}

static void further(CadAt line, const char *fn, V from, V to) {
    lib_point(line, fn, "a point", to);
    if (v_length(v_sub(to, from)) < LIB_NEAR_MM)
        cad_fail(line, "%s: the path is already at %s; the next point has to be another one", fn, lib_point_text(from));
}

static void add_edge(CadAt line, const char *fn, PathData *p, Occ edge, V to) {
    if (p->edges.len == MAX_POINTS) cad_fail(line, "%s: the path has more than %d pieces", fn, MAX_POINTS);
    list_push(lib_arena(), &p->edges, lib_checked(line, fn, edge));
    list_push(lib_arena(), &p->points, to);
    p->at = to;
}

void cad_line_to_(CadAt line, Path p, V to) {
    lib_enter(line, "line_to");
    PathData *data = path_of(line, "line_to", p);
    further(line, "line_to", data->at, to);
    add_edge(line, "line_to", data, occ_line(data->at, to), to);
}

void cad_arc_to_(CadAt line, Path p, V through, V to) {
    lib_enter(line, "arc_to");
    PathData *data = path_of(line, "arc_to", p);
    further(line, "arc_to", data->at, through);
    further(line, "arc_to", through, to);
    if (v_length(v_sub(to, data->at)) < LIB_NEAR_MM)
        cad_fail(line, "arc_to: the arc ends where it starts; circle() makes a whole circle");
    V a = v_unit(v_sub(through, data->at)), b = v_unit(v_sub(to, data->at));
    if (v_length(v_cross(a, b)) < 1e-9)
        cad_fail(line, "arc_to: the three points are in a straight line, so there is no arc; use line_to()");
    list_push(lib_arena(), &data->points, through);
    data->curved = true;
    add_edge(line, "arc_to", data, occ_arc(data->at, through, to), to);
}

void cad_curve_to_(CadAt line, Path p, V control1, V control2, V to) {
    lib_enter(line, "curve_to");
    PathData *data = path_of(line, "curve_to", p);
    V points[4] = {data->at, control1, control2, to};
    for (int i = 1; i < 4; i++) lib_point(line, "curve_to", "a point", points[i]);
    if (v_length(v_sub(control1, data->at)) + v_length(v_sub(control2, data->at)) + v_length(v_sub(to, data->at)) <
        LIB_NEAR_MM)
        cad_fail(line, "curve_to: all the points are where the path already is");
    list_push(lib_arena(), &data->points, control1);
    list_push(lib_arena(), &data->points, control2);
    data->curved = true;
    add_edge(line, "curve_to", data, occ_bezier(points, 4), to);
}

void cad_smooth_to_(CadAt line, Path p, const V *items) {
    lib_enter(line, "smooth_to");
    PathData *data = path_of(line, "smooth_to", p);
    LIST(V) points = {};
    list_push(lib_arena(), &points, data->at);
    for (int i = 0; items[i].x != -0x1p1023; i++) {
        if ((int)points.len > MAX_POINTS) cad_fail(line, "smooth_to: more than %d points", MAX_POINTS);
        further(line, "smooth_to", points.items[points.len - 1], items[i]);
        list_push(lib_arena(), &points, items[i]);
    }
    if (points.len < 2) cad_fail(line, "smooth_to: give the points the curve goes through");
    for (size_t i = 1; i + 1 < points.len; i++) list_push(lib_arena(), &data->points, points.items[i]);
    data->curved = true;
    add_edge(line, "smooth_to", data, occ_spline(points.items, (int)points.len), points.items[points.len - 1]);
}

Shape cad_fill_(CadAt line, Path p) {
    lib_enter(line, "fill");
    PathData *data = path_of(line, "fill", p);
    if (!data->edges.len) cad_fail(line, "fill: the path has only its start; add line_to(), arc_to() or curves");
    V normal;
    bool flat;
    if (!plane_of(data->points.items, data->points.len, &normal, &flat))
        cad_fail(line, flat ? "fill: the path is one straight line, so there is nothing inside it"
                            : "fill: the path does not lie in one plane");
    Items edges = {};
    list_for(Occ, e, &data->edges) list_push(lib_arena(), &edges, *e);
    if (v_length(v_sub(data->at, data->start)) >= LIB_NEAR_MM)
        list_push(lib_arena(), &edges, lib_checked(line, "fill", occ_line(data->at, data->start)));
    Occ wire = occ_wire(edges.items, (int)edges.len);
    Occ face = wire ? occ_face(wire, nullptr, 0) : nullptr;
    if (!face || !occ_valid(face) || occ_area(face) < 1e-9)
        cad_fail(
            line,
            "fill: there is no flat shape inside this path: it crosses or touches itself (the closing line back to %s counts too)",
            lib_point_text(data->start));
    return lib_made(line, "fill", upright_as_stood(line, "fill", face));
}

Shape cad_wire_(CadAt line, Path p) {
    lib_enter(line, "wire");
    PathData *data = path_of(line, "wire", p);
    if (!data->edges.len) cad_fail(line, "wire: the path has only its start; add line_to(), arc_to() or curves");
    return lib_made(line, "wire", occ_wire(data->edges.items, (int)data->edges.len));
}

Shape cad_helix_(CadAt line, double r, double pitch, double height) {
    lib_enter(line, "helix");
    lib_size(line, "helix", "r", r);
    lib_size(line, "helix", "pitch", pitch);
    lib_size(line, "helix", "height", height);
    if (height / pitch > 1000) cad_fail(line, "helix: %g turns are more than 1000", height / pitch);
    return lib_made(line, "helix", occ_helix(r, pitch, height));
}
