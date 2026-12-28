// The pictures of `cad_look` and `cad_build`: views of a part, cuts, outlines, rulers and hole labels, side by side in
// one PNG. There is no display, so everything is drawn here, the way cad_build.py drew it with numpy and Pillow: twice
// the size into a depth buffer, then scaled down with Pillow's Lanczos filter.
#include "base/hash.h"
#include "cad/font.h"
#include "cad/internal.h"

#include <math.h>

enum { MAX_VIEWS = 4, SHARPER = 2, MAX_LABELLED = 60, SMALL = 14, LARGE = 18 };

typedef struct Rgb {
    uint8_t c[3];
} Rgb;
static const Rgb PART = {{168, 184, 204}}, CONTEXT = {{236, 178, 96}}, CUT = {{214, 84, 72}},
                 CONTEXT_CUT = {{176, 112, 20}};
static const Rgb WHITE = {{255, 255, 255}}, LINE_INK = {{28, 32, 40}};

typedef struct ViewName {
    const char *name;
    V toward, right; // towards the viewer, and to the right
} ViewName;
static const ViewName VIEWS[] = {
    {"front", {0, -1, 0}, {1, 0, 0}}, {"back", {0, 1, 0}, {-1, 0, 0}},       {"right", {1, 0, 0}, {0, 1, 0}},
    {"left", {-1, 0, 0}, {0, -1, 0}}, {"top", {0, 0, 1}, {1, 0, 0}},         {"bottom", {0, 0, -1}, {1, 0, 0}},
    {"iso", {1, -1, 1}, {1, 1, 0}},   {"iso_back", {-1, 1, 1}, {-1, -1, 0}}, {"iso_below", {1, -1, -1}, {1, 1, 0}},
};

typedef struct View {
    V toward, right, up;
    int axis; // of a cut: 0 1 2; -1: none
    double at;
    const char *seen_from; // of a cut
} View;

static const ViewName *named_view(Str name) {
    for (size_t i = 0; i < COUNT_OF(VIEWS); i++)
        if (str_eq(name, str_from(VIEWS[i].name))) return &VIEWS[i];
    return nullptr;
}

// `x=10`, `z=-2.5`: ^([xyz])=(-?\d+(\.\d+)?)$
static bool section(Str text, int *axis, double *at) {
    if (text.len < 3 || text.ptr[0] < 'x' || text.ptr[0] > 'z' || text.ptr[1] != '=') return false;
    size_t i = 2 + (text.ptr[2] == '-' ? 1 : 0), digits = 0, point = 0;
    for (; i < text.len; i++) {
        char c = text.ptr[i];
        if (c >= '0' && c <= '9')
            digits++;
        else if (c == '.' && !point && digits)
            point = 1, digits = 0;
        else
            return false;
    }
    if (!digits || !str_to_f64(str_from_pos(text, 2), at)) return false;
    *axis = text.ptr[0] - 'x';
    return true;
}

// ---- what was asked for ---------------------------------------------------------------------------------------------
// What argparse said when the value of an option could not be read at all.
static const char *USAGE =
    "usage: physical-cad build --source /abs/part.c --out-dir /abs/dir, or inspect, look or compare";

// Python's repr() of a string or a number, for the message that names a wrong view.
static Str repr(Arena *a, const Json *v) {
    if (v->type == J_NULL) return S("None");
    if (v->type == J_BOOL) return v->b ? S("True") : S("False");
    if (v->type == J_INT) return str_fmt(a, "%lld", (long long)v->i);
    if (v->type == J_UINT) return str_fmt(a, "%llu", (unsigned long long)v->u);
    Buf out = {};
    if (v->type == J_FLOAT) {
        char digits[24];
        int exp = 0, n = float_digits(v->f, false, digits, &exp);
        if (v->f < 0 || (v->f == 0 && signbit(v->f))) buf_char(&out, '-');
        if (exp < -4 || exp >= 16) {
            buf_char(&out, digits[0]);
            if (n > 1) buf_fmt(&out, ".%.*s", n - 1, digits + 1);
            buf_fmt(&out, "e%+03d", exp);
        } else {
            for (int i = MIN(exp, 0); i < n || i <= exp + 1; i++) {
                if (i == exp + 1) buf_char(&out, '.');
                buf_char(&out, i >= 0 && i < n ? digits[i] : '0');
            }
        }
        return buf_take(&out, a);
    }
    Str s = v->s;
    char quote = str_find_char(s, '\'') >= 0 && str_find_char(s, '"') < 0 ? '"' : '\'';
    buf_char(&out, quote);
    for (size_t pos = 0; pos < s.len;) {
        uint32_t c = utf8_next(s, &pos);
        if (c == (uint32_t)quote || c == '\\')
            buf_char(&out, '\\'), buf_char(&out, (char)c);
        else if (c == '\n')
            buf_str(&out, S("\\n"));
        else if (c == '\r')
            buf_str(&out, S("\\r"));
        else if (c == '\t')
            buf_str(&out, S("\\t"));
        else if (c < 0x20 || (c >= 0x7F && c <= 0xA0) || c == 0xAD)
            buf_fmt(&out, "\\x%02x", c);
        else if ((c >= 0x2000 && c <= 0x200F) || (c >= 0x2028 && c <= 0x202F) || c == 0xFEFF)
            buf_fmt(&out, "\\u%04x", c);
        else {
            char bytes[4];
            buf_add(&out, bytes, utf8_encode(c, bytes));
        }
    }
    buf_char(&out, quote);
    return buf_take(&out, a);
}

bool views_parse(Arena *a, Str json, StrList *out, Err *err) {
    *out = (StrList){};
    Json v = {};
    Err not_json = {};
    if (!json_parse(a, json, &v, &not_json)) return fail(a, err, 0, "%s", USAGE);
    if (v.type != J_ARR || v.arr.len < 1 || v.arr.len > MAX_VIEWS) return fail(a, err, 0, "give 1 to 4 views");
    for (size_t i = 0; i < v.arr.len; i++) {
        const Json *it = &v.arr.items[i];
        if (it->type == J_ARR || it->type == J_OBJ) return fail(a, err, 0, "%s", USAGE); // unhashable in Python
        int axis = 0;
        double at = 0;
        if (it->type != J_STR || (!named_view(it->s) && !section(it->s, &axis, &at))) {
            Str shown = repr(a, it);
            return fail(
                a, err, 0,
                "unknown view %.*s: use front, back, right, left, top, bottom, iso, iso_back, iso_below, or a cut "
                "such as `x=10`, `y=0`, `z=2.5`",
                STR_ARG(shown));
        }
        list_push(a, out, it->s);
    }
    return true;
}

bool zoom_parse(Arena *a, Str json, CadZoom *out, Err *err) {
    *out = (CadZoom){};
    if (json.len == 0) return true;
    Json v = {};
    Err not_json = {};
    if (!json_parse(a, json, &v, &not_json)) return fail(a, err, 0, "JSONDecodeError: %.*s", STR_ARG(not_json.msg));
    // What Python calls false means no zoom.
    if (v.type == J_NULL || (v.type == J_BOOL && !v.b) || (v.type == J_INT && v.i == 0) ||
        (v.type == J_FLOAT && v.f == 0) || (v.type == J_STR && v.s.len == 0) ||
        ((v.type == J_ARR || v.type == J_OBJ) && json_len(&v) == 0))
        return true;
    const Json *at = json_get(&v, "at"), *size = json_get(&v, "size");
    if (!at) return fail(a, err, 0, "KeyError: 'at'");
    if (!size) return fail(a, err, 0, "KeyError: 'size'");
    double p[3] = {};
    if (json_len(at) != 3 || !json_f64(json_at(at, 0), &p[0]) || !json_f64(json_at(at, 1), &p[1]) ||
        !json_f64(json_at(at, 2), &p[2]) || !json_f64(size, &out->size) || !(out->size > 0))
        return fail(a, err, 0, "zoom needs `at` as [x, y, z] and a `size` above 0 mm");
    out->has = true;
    out->at = (V){p[0], p[1], p[2]};
    return true;
}

// ---- drawing on an image of three channels --------------------------------------------------------------------------
static Image image_of(Arena *a, int w, int h) {
    Image img = {(uint32_t)w, (uint32_t)h, 3, NEW_N(a, uint8_t, (size_t)w *(size_t)h * 3)};
    memset(img.pixels, 255, (size_t)w * (size_t)h * 3);
    return img;
}

static void put(Image *img, int x, int y, Rgb colour) {
    if (x >= 0 && y >= 0 && x < (int)img->width && y < (int)img->height)
        memcpy(img->pixels + 3 * ((size_t)y * img->width + (size_t)x), colour.c, 3);
}

static void fill(Image *img, int x0, int y0, int x1, int y1, Rgb colour) { // both corners are filled
    for (int y = MAX(y0, 0); y <= MIN(y1, (int)img->height - 1); y++)
        for (int x = MAX(x0, 0); x <= MIN(x1, (int)img->width - 1); x++) put(img, x, y, colour);
}

// A pixel coordinate as Pillow takes it for lines: the whole part, kept in reach of an int.
static int coordinate(double v) { return v > 1e6 ? 1000000 : v < -1e6 ? -1000000 : isnan(v) ? 0 : (int)v; }

typedef struct Side {
    int x0, y0, lo, hi; // where it starts, and its rows
    float slope;
} Side;

static int round_half_up(float f) { return (int)(f >= 0 ? floorf(f + 0.5F) : -floorf(fabsf(f) + 0.5F)); }
static int round_half_down(float f) { return (int)(f >= 0 ? ceilf(f - 0.5F) : -ceilf(fabsf(f) - 0.5F)); }

static void sort_floats(float *v, int n) {
    for (int i = 1; i < n; i++)
        for (int k = i; k > 0 && v[k] < v[k - 1]; k--) {
            float swap = v[k];
            v[k] = v[k - 1], v[k - 1] = swap;
        }
}

// A line wider than a pixel is a four-cornered polygon, filled row by row as Pillow's ImagingDrawWideLine does.
static void wide_line(Image *img, int x0, int y0, int x1, int y1, int width, Rgb colour) {
    int dx = x1 - x0, dy = y1 - y0;
    if (dx == 0 && dy == 0) {
        put(img, x0, y0, colour);
        return;
    }
    double length = hypot(dx, dy), half = (width - 1) / 2.0;
    double most = floor(half + 0.5) / length, least = ceil(half - 0.5) / length;
    int dx_lo = round_half_down((float)(least * dy)), dx_hi = round_half_down((float)(most * dy));
    int dy_lo = round_half_down((float)(least * dx)), dy_hi = round_half_down((float)(most * dx));
    const int corner[4][2] = {
        {x0 - dx_lo, y0 + dy_hi}, {x1 - dx_lo, y1 + dy_hi}, {x1 + dx_hi, y1 - dy_lo}, {x0 + dx_hi, y0 - dy_lo}};
    Side sides[4];
    int count = 0, top = INT32_MAX, bottom = INT32_MIN;
    for (int i = 0; i < 4; i++) {
        const int *from = corner[i], *to = corner[(i + 1) % 4];
        int lo = MIN(from[1], to[1]), hi = MAX(from[1], to[1]);
        top = MIN(top, lo), bottom = MAX(bottom, hi);
        if (lo == hi)
            fill(img, MIN(from[0], to[0]), lo, MAX(from[0], to[0]), lo, colour);
        else
            sides[count++] = (Side){from[0], from[1], lo, hi, (float)(to[0] - from[0]) / (float)(to[1] - from[1])};
    }
    top = MAX(top, 0);
    bottom = MIN(bottom, (int)img->height - 1);
    for (int y = top; y <= bottom; y++) {
        float cross[8];
        int n = 0;
        for (int i = 0; i < count; i++) {
            const Side *s = &sides[i];
            if (y < s->lo || y > s->hi) continue;
            cross[n] = (float)(y - s->y0) * s->slope + (float)s->x0;
            n++;
            if (y == s->hi && y < bottom) cross[n] = cross[n - 1], n++; // a corner counts for both its sides
        }
        sort_floats(cross, n);
        for (int i = 1, next = INT32_MIN; i < n; i += 2) {
            int to = round_half_down(cross[i]), from = MAX(round_half_up(cross[i - 1]), next);
            if (to < from) continue;
            fill(img, from, y, to, y, colour);
            next = to + 1;
        }
    }
}

// ---- triangles ------------------------------------------------------------------------------------------------------
typedef struct Dot {
    double x, y, z; // pixels of the large picture; z: towards the viewer, larger is nearer
} Dot;
typedef struct Tri {
    uint32_t a, b, c;
    Rgb colour;
} Tri;
typedef struct Scene {
    LIST(Dot) dots;
    LIST(Tri) tris;
} Scene;

typedef struct Raster {
    int w, h;
    double *nearest; // the depth in front at each pixel; -infinity: background
    int32_t *owner;  // the triangle there, or -1
} Raster;

static int bound(double v, int most) { return v < 0 ? 0 : v > most ? most : (int)v; }

// Narrows the pixels [*from, *to) of a row to about those with `at + slope * x >= -1e-9`, with some to spare.
static void narrow(double at, double slope, int *from, int *to) {
    if (slope == 0) {
        if (at < -1e-6) *to = *from;
        return;
    }
    double edge = (-1e-9 - at) / slope; // the pixel where it changes
    if (!(edge > -1e9 && edge < 1e9)) return;
    if (slope > 0)
        *from = MAX(*from, (int)floor(edge) - 2);
    else
        *to = MIN(*to, (int)ceil(edge) + 2);
}

// Which triangle is in front at each pixel; of equals, the last one.
static void rasterise(const Scene *scene, Raster *r) {
    for (size_t i = 0; i < scene->tris.len; i++) {
        const Tri *t = &scene->tris.items[i];
        Dot a = scene->dots.items[t->a], b = scene->dots.items[t->b], c = scene->dots.items[t->c];
        double area = (b.x - a.x) * (c.y - a.y) - (b.y - a.y) * (c.x - a.x);
        if (!(fabs(area) > 1e-9)) continue;
        int x_lo = bound(floor(fmin(a.x, fmin(b.x, c.x))), r->w),
            x_hi = bound(ceil(fmax(a.x, fmax(b.x, c.x))) + 1, r->w);
        int y_lo = bound(floor(fmin(a.y, fmin(b.y, c.y))), r->h),
            y_hi = bound(ceil(fmax(a.y, fmax(b.y, c.y))) + 1, r->h);
        // How the two weights change from one pixel to the next along a row.
        double wb_slope = (c.y - a.y) / area, wc_slope = -(b.y - a.y) / area;
        for (int y = y_lo; y < y_hi; y++) {
            double py = y + 0.5;
            int from = x_lo, to = x_hi;
            double wb0 = ((0.5 - a.x) * (c.y - a.y) - (py - a.y) * (c.x - a.x)) / area;
            double wc0 = ((b.x - a.x) * (py - a.y) - (b.y - a.y) * (0.5 - a.x)) / area;
            narrow(wb0, wb_slope, &from, &to);
            narrow(wc0, wc_slope, &from, &to);
            narrow(1 - wb0 - wc0, -wb_slope - wc_slope, &from, &to);
            double *nearest = r->nearest + (size_t)y * (size_t)r->w;
            int32_t *owner = r->owner + (size_t)y * (size_t)r->w;
            for (int x = from; x < to; x++) {
                double px = x + 0.5;
                double wb = ((px - a.x) * (c.y - a.y) - (py - a.y) * (c.x - a.x)) / area;
                double wc = ((b.x - a.x) * (py - a.y) - (b.y - a.y) * (px - a.x)) / area;
                if (!(wb >= -1e-9 && wc >= -1e-9 && wb + wc <= 1 + 1e-9)) continue;
                double z = a.z * (1 - wb - wc) + b.z * wb + c.z * wc;
                if (z >= nearest[x]) nearest[x] = z, owner[x] = (int32_t)i;
            }
        }
    }
}

// ---- scaling down ---------------------------------------------------------------------------------------------------
// Pillow's Lanczos resampling of 8-bit pictures, to half the size: fixed-point weights, across and then down.
enum { TAPS = 14, PRECISION = 22 };
typedef struct Weights {
    int first, count;
    int32_t k[TAPS];
} Weights;

static double lanczos(double x) {
    if (x < -3 || x >= 3) return 0;
    if (x == 0) return 1;
    double a = x * M_PI, b = x / 3 * M_PI;
    return sin(a) / a * (sin(b) / b);
}

static Weights *weights_for(Arena *a, int in, int out) {
    Weights *all = NEW_N(a, Weights, (size_t)out);
    double scale = (double)in / out, support = 3 * scale;
    for (int o = 0; o < out; o++) {
        double centre = (o + 0.5) * scale, k[TAPS], sum = 0;
        Weights *w = &all[o];
        w->first = MAX((int)(centre - support + 0.5), 0);
        w->count = MIN((int)(centre + support + 0.5), in) - w->first;
        w->count = MIN(w->count, TAPS);
        for (int i = 0; i < w->count; i++) sum += k[i] = lanczos((i + w->first - centre + 0.5) * (1 / scale));
        for (int i = 0; i < w->count; i++) {
            double v = sum != 0 ? k[i] / sum : k[i];
            w->k[i] = v < 0 ? (int32_t)(-0.5 + v * (1 << PRECISION)) : (int32_t)(0.5 + v * (1 << PRECISION));
        }
    }
    return all;
}

static uint8_t clip8(int32_t v) {
    v >>= PRECISION;
    return v < 0 ? 0 : v > 255 ? 255 : (uint8_t)v;
}

// `big` is twice the size of `out`.
static void scale_down(Arena *a, const Image *big, Image *out) {
    int w = (int)out->width, h = (int)out->height, W = (int)big->width, H = (int)big->height;
    const Weights *across = weights_for(a, W, w), *down = weights_for(a, H, h);
    uint8_t *half = NEW_N(a, uint8_t, (size_t)w *(size_t)H * 3);
    for (int y = 0; y < H; y++) {
        const uint8_t *row = big->pixels + (size_t)y * (size_t)W * 3;
        for (int x = 0; x < w; x++) {
            const Weights *k = &across[x];
            int32_t sum[3] = {1 << (PRECISION - 1), 1 << (PRECISION - 1), 1 << (PRECISION - 1)};
            for (int i = 0; i < k->count; i++)
                for (int c = 0; c < 3; c++) sum[c] += row[3 * (k->first + i) + c] * k->k[i];
            for (int c = 0; c < 3; c++) half[((size_t)y * (size_t)w + (size_t)x) * 3 + (size_t)c] = clip8(sum[c]);
        }
    }
    int32_t *sums = NEW_N(a, int32_t, (size_t)w * 3);
    for (int y = 0; y < h; y++) {
        const Weights *k = &down[y];
        for (int x = 0; x < w * 3; x++) sums[x] = 1 << (PRECISION - 1);
        for (int i = 0; i < k->count; i++) {
            const uint8_t *row = half + (size_t)(k->first + i) * (size_t)w * 3;
            for (int x = 0; x < w * 3; x++) sums[x] += row[x] * k->k[i];
        }
        uint8_t *to = out->pixels + (size_t)y * (size_t)w * 3;
        for (int x = 0; x < w * 3; x++) to[x] = clip8(sums[x]);
    }
}

// ---- one view -------------------------------------------------------------------------------------------------------
typedef struct Body {
    Occ shape;
    Rgb colour, cut_colour;
} Body;

// Where points of space fall on a tile.
typedef struct Projection {
    V toward, right, up;
    double centre_x, centre_y, scale, middle_x, middle_y;
} Projection;

static void project(const Projection *p, V at, double k, double *x, double *y) {
    *x = (p->middle_x + (v_dot(at, p->right) - p->centre_x) * p->scale) * k;
    *y = (p->middle_y + (v_dot(at, p->up) - p->centre_y) * -p->scale) * k;
}

static Dot dot_of(const Projection *p, V at) {
    Dot d = {0, 0, v_dot(at, p->toward)};
    project(p, at, SHARPER, &d.x, &d.y);
    return d;
}

static double axis_of(V p, int axis) { return axis == 0 ? p.x : axis == 1 ? p.y : p.z; }

// The half of the shape behind the cut, as the view of the cut sees it. *out is null when nothing is left.
static bool cut_half(Arena *a, Occ shape, int axis, double at, Occ *out, Err *err) {
    *out = nullptr;
    Bounds box = {};
    if (!occ_bounds(shape, &box)) return fail(a, err, 0, "%s", occ_error());
    double lo[3] = {box.min.x - 1, box.min.y - 1, box.min.z - 1}, hi[3] = {box.max.x + 1, box.max.y + 1, box.max.z + 1};
    if (axis == 1)
        lo[axis] = fmax(lo[axis], at);
    else
        hi[axis] = fmin(hi[axis], at);
    if (hi[axis] - lo[axis] <= 1e-6) return true;
    V size = {hi[0] - lo[0], hi[1] - lo[1], hi[2] - lo[2]};
    V centre = {(lo[0] + hi[0]) / 2, (lo[1] + hi[1]) / 2, (lo[2] + hi[2]) / 2};
    Occ block = occ_box((V){-size.x / 2, -size.y / 2, -size.z / 2}, size);
    if (block) block = occ_moved(block, mat_move(centre));
    Occ half = block ? occ_common(shape, block) : nullptr;
    Occ *solids = nullptr;
    int count = half ? occ_subs(half, OCC_SOLID, &solids) : -1;
    if (count < 0) return fail(a, err, 0, "%s", occ_error());
    if (count > 0) *out = half;
    return true;
}

typedef struct Outline {
    const V *points;
    int count;
} Outline;
typedef LIST(Outline) Outlines;

// The outline of every face, without the seams the kernel adds to round faces.
static bool outlines_of(Arena *a, Occ body, double step, Outlines *out, Err *err) {
    Occ *faces = nullptr;
    int face_count = occ_subs(body, OCC_FACE, &faces);
    if (face_count < 0) return fail(a, err, 0, "%s", occ_error());
    Index *seen = index_new(a, 4 * (size_t)face_count);
    for (int f = 0; f < face_count; f++) {
        Occ *edges = nullptr;
        int edge_count = occ_subs(faces[f], OCC_EDGE, &edges);
        if (edge_count < 0) return fail(a, err, 0, "%s", occ_error());
        for (int e = 0; e < edge_count; e++) {
            uint64_t *key = NEW(a, uint64_t);
            *key = occ_key(edges[e]);
            if (!index_put(seen, (Str){(const char *)key, sizeof *key}, 0)) continue;
            V *points = nullptr;
            int n = occ_edge_points(edges[e], faces[f], step, &points);
            if (n < 0) return fail(a, err, 0, "%s", occ_error());
            if (n > 1) list_push(a, out, (Outline){points, n});
        }
    }
    return true;
}

// The mesh of one body, shaded, into the scene.
static bool add_body(Arena *a, Occ shape, const Body *body, const View *view, const Projection *p, Scene *scene,
                     Err *err) {
    Occ *faces = nullptr;
    int face_count = occ_subs(shape, OCC_FACE, &faces);
    OccMesh mesh = {};
    if (face_count < 0 || !occ_mesh(shape, fmax(0.002, 0.25 / p->scale), false, face_count < 300 ? 0.15 : 0.5, &mesh))
        return fail(a, err, 0, "%s", occ_error());
    if (mesh.point_count > INT32_MAX - scene->dots.len || mesh.triangle_count > INT32_MAX - scene->tris.len)
        return fail(a, err, 0, "the mesh is too large to draw");
    uint32_t first = (uint32_t)scene->dots.len;
    for (size_t i = 0; i < mesh.point_count; i++) list_push(a, &scene->dots, dot_of(p, mesh.points[i]));
    V light = v_sub(v_add(v_scale(view->toward, 0.75), v_scale(view->up, 0.35)), v_scale(view->right, 0.45));
    for (size_t i = 0; i < mesh.triangle_count; i++) {
        const uint32_t *corner = mesh.corners[i];
        V m0 = mesh.points[corner[0]], m1 = mesh.points[corner[1]], m2 = mesh.points[corner[2]];
        V normal = v_cross(v_sub(m1, m0), v_sub(m2, m0));
        double length = fmax(v_length(normal), 1e-12);
        normal = (V){normal.x / length, normal.y / length, normal.z / length};
        double lit = v_dot(normal, light);
        lit = 0.42 + 0.58 * (lit < 0 ? 0 : lit > 1 ? 1 : lit);
        Tri t = {first + corner[0], first + corner[1], first + corner[2], {}};
        for (int c = 0; c < 3; c++) t.colour.c[c] = (uint8_t)(lit * body->colour.c[c]);
        if (view->axis >= 0 && fabs(axis_of(m0, view->axis) - view->at) < 1e-4 &&
            fabs(axis_of(m1, view->axis) - view->at) < 1e-4 && fabs(axis_of(m2, view->axis) - view->at) < 1e-4)
            t.colour = body->cut_colour;
        list_push(a, &scene->tris, t);
    }
    return true;
}

// The outlines on the large picture: 2 x 2 pixels a step, where they are not hidden.
static void draw_outlines(Image *big, const Raster *r, const Projection *p, const Outlines *lines) {
    double slack = 1.2 / p->scale;
    for (size_t l = 0; l < lines->len; l++) {
        const Outline *line = &lines->items[l];
        for (int s = 0; s + 1 < line->count; s++) {
            Dot from = dot_of(p, line->points[s]), to = dot_of(p, line->points[s + 1]);
            double dx = to.x - from.x, dy = to.y - from.y;
            double steps = ceil(sqrt(dx * dx + dy * dy));
            int n = steps >= 1e6 ? 1000000 : steps >= 1 ? (int)steps : 1;
            for (int k = 0; k < n; k++) {
                double f = (double)k / n;
                double x = floor(from.x * (1 - f) + to.x * f), y = floor(from.y * (1 - f) + to.y * f);
                if (!(x >= -1 && y >= -1 && x < r->w && y < r->h)) continue;
                double z = from.z * (1 - f) + to.z * f;
                for (int j = 0; j < 4; j++) {
                    int px = (int)x + (j & 1), py = (int)y + (j >> 1);
                    if (px >= 0 && px < r->w && py >= 0 && py < r->h &&
                        z >= r->nearest[(size_t)py * (size_t)r->w + (size_t)px] - slack)
                        put(big, px, py, LINE_INK);
                }
            }
        }
    }
}

// Round steps of 1, 2 or 5 covering lo..hi, about `want` of them.
typedef struct Ticks {
    double first, step;
    int count;
} Ticks;

static Ticks ticks(double lo, double hi, int want) {
    double rough = (hi - lo) / want, step = 0;
    for (int e = -3; e < 9 && !(step > 0); e++) {
        static const int multiples[] = {1, 2, 5};
        for (int m = 0; m < 3; m++) {
            double s = multiples[m] * pow(10.0, e);
            if (s >= rough) {
                step = s;
                break;
            }
        }
    }
    if (!(step > 0)) return (Ticks){};
    double from = ceil(lo / step), to = floor(hi / step);
    if (!(fabs(from) < 1e15 && to >= from && to - from < 1000)) return (Ticks){0, step, 0};
    return (Ticks){from, step, (int)(to - from) + 1};
}
static double tick(Ticks t, int i) { return (t.first + i) * t.step; }

static void text(const Font *font, Image *img, double x, double y, Str words, int size, const char *anchor,
                 Rgb colour) {
    TextStyle style = {size, {colour.c[0], colour.c[1], colour.c[2]}, anchor, 0, {}};
    font_draw(font, img, x, y, words, style);
}

// The labels of the holes whose opening this view sees.
static void draw_labels(const Font *font, Image *img, const View *view, const Projection *p, const Raster *r,
                        const Features *marks) {
    for (size_t i = 0; i < marks->found.len; i++) {
        const Feature *f = &marks->found.items[i];
        if (!f->steps.len) continue;
        const Round *first = &f->steps.items[0], *last = &f->steps.items[f->steps.len - 1];
        for (int end = 0; end < 2; end++) {
            double sign = end ? 1 : -1;
            if (!(end ? f->opens_hi : f->opens_lo) || v_dot(v_scale(first->axis, sign), view->toward) < 0.3) continue;
            V at = v_add(first->origin, v_scale(first->axis, end ? last->hi : first->lo));
            double x = 0, y = 0;
            project(p, at, 1, &x, &y);
            int col = coordinate(x * SHARPER), row = coordinate(y * SHARPER);
            if (row >= 0 && row < r->h && col >= 0 && col < r->w &&
                r->nearest[(size_t)row * (size_t)r->w + (size_t)col] <= v_dot(at, view->toward) + 0.05) {
                TextStyle style = {SMALL, {190, 20, 30}, "mm", 3, {255, 255, 255}};
                font_draw(font, img, x, y, str_from(f->id), style);
                break;
            }
        }
    }
}

static int largest_axis(V v) {
    double x = fabs(v.x), y = fabs(v.y), z = fabs(v.z);
    return x >= y && x >= z ? 0 : y >= z ? 1 : 2;
}

// Rulers with the numbers of the two axes across the picture.
static void draw_rulers(Arena *a, const Font *font, Image *img, const View *view, const Projection *p, double room_x,
                        double room_y, int left, int top, int foot) {
    int w = (int)img->width, h = (int)img->height;
    int across = largest_axis(view->right), up = largest_axis(view->up);
    double sign_x = axis_of(view->right, across) < 0 ? -1 : 1, sign_y = axis_of(view->up, up) < 0 ? -1 : 1;
    fill(img, 0, h - foot + 6, w, h, WHITE);
    fill(img, 0, top - 6, left - 8, h, WHITE);
    static const Rgb mark = {{90, 90, 90}}, ink = {{60, 60, 60}};
    double half_x = room_x / p->scale / 2, half_y = room_y / p->scale / 2;
    Ticks t = ticks(p->centre_x - half_x, p->centre_x + half_x, 9);
    for (int i = 0; i < t.count; i++) {
        double x = p->middle_x + (tick(t, i) - p->centre_x) * p->scale;
        fill(img, coordinate(x), h - foot + 6, coordinate(x), h - foot + 12, mark);
        text(font, img, x, h - foot + 14, num_text(a, tick(t, i) * sign_x, 3), SMALL, "ma", ink);
    }
    t = ticks(p->centre_y - half_y, p->centre_y + half_y, 8);
    for (int i = 0; i < t.count; i++) {
        double y = p->middle_y - (tick(t, i) - p->centre_y) * p->scale;
        fill(img, left - 14, coordinate(y), left - 8, coordinate(y), mark);
        text(font, img, left - 17, y, num_text(a, tick(t, i) * sign_y, 3), SMALL, "rm", ink);
    }
    Str label = str_fmt(a, "mm; %c across, %c up", "XYZ"[across], "XYZ"[up]);
    text(font, img, w - 12, 9, label, SMALL, "ra", ink);
}

// A slanted view: which way X, Y and Z point, and a bar of a round length.
static void draw_axes(Arena *a, const Font *font, Image *img, const View *view, double scale, double extent) {
    int w = (int)img->width, h = (int)img->height;
    static const Rgb ink = {{20, 20, 20}}, stem = {{60, 60, 60}};
    static const V axes[3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}};
    static const char *names[3] = {"X", "Y", "Z"};
    for (int i = 0; i < 3; i++) {
        double x = v_dot(axes[i], view->right), y = -v_dot(axes[i], view->up);
        double tip_x = 46 + 32 * x, tip_y = (h - 46) + 32 * y;
        wide_line(img, 46, h - 46, coordinate(tip_x), coordinate(tip_y), 2, stem);
        text(font, img, tip_x + 9 * x, tip_y + 9 * y, str_from(names[i]), SMALL, "mm", ink);
    }
    Ticks t = ticks(0, extent, 5);
    double length = tick(t, 1);
    wide_line(img, coordinate(w - 24 - length * scale), h - 22, w - 24, h - 22, 3, ink);
    Str number = num_text(a, length, 3);
    text(font, img, w - 24, h - 28, str_fmt(a, "%.*s mm", STR_ARG(number)), SMALL, "rs", ink);
}

static View view_of(Str name) {
    View v = {.axis = -1};
    const ViewName *named = named_view(name);
    if (!named && section(name, &v.axis, &v.at)) {
        v.seen_from = v.axis == 0 ? "right" : v.axis == 1 ? "front" : "top";
        named = named_view(str_from(v.seen_from));
    }
    if (!named) named = &VIEWS[0];
    v.toward = v_unit(named->toward);
    v.right = v_unit(named->right);
    v.up = v_cross(v.toward, v.right);
    return v;
}

// One view into `img`. `a` holds everything it needs on the way and can be freed afterwards.
static bool tile(Arena *a, const Font *font, const Body *bodies, int body_count, Str name, CadZoom zoom,
                 const Features *marks, Image *img, Err *err) {
    int w = (int)img->width, h = (int)img->height;
    View view = view_of(name);
    bool square = fmax(fabs(view.toward.x), fmax(fabs(view.toward.y), fabs(view.toward.z))) > 0.999;

    // Every view keeps the uncut size, so a cut lines up with the plain view.
    V lo = {INFINITY, INFINITY, INFINITY}, hi = {-INFINITY, -INFINITY, -INFINITY};
    for (int i = 0; i < body_count; i++) {
        Bounds box = {};
        if (!occ_bounds(bodies[i].shape, &box)) return fail(a, err, 0, "%s", occ_error());
        lo = (V){fmin(lo.x, box.min.x), fmin(lo.y, box.min.y), fmin(lo.z, box.min.z)};
        hi = (V){fmax(hi.x, box.max.x), fmax(hi.y, box.max.y), fmax(hi.z, box.max.z)};
    }
    double across_lo = INFINITY, across_hi = -INFINITY, high_lo = INFINITY, high_hi = -INFINITY;
    for (int i = 0; i < 8; i++) {
        V end = {i & 1 ? hi.x : lo.x, i & 2 ? hi.y : lo.y, i & 4 ? hi.z : lo.z};
        across_lo = fmin(across_lo, v_dot(end, view.right)), across_hi = fmax(across_hi, v_dot(end, view.right));
        high_lo = fmin(high_lo, v_dot(end, view.up)), high_hi = fmax(high_hi, v_dot(end, view.up));
    }
    Projection p = {.toward = view.toward,
                    .right = view.right,
                    .up = view.up,
                    .centre_x = (across_lo + across_hi) / 2,
                    .centre_y = (high_lo + high_hi) / 2};
    double extent_x = across_hi - across_lo, extent_y = high_hi - high_lo;
    if (zoom.has) {
        p.centre_x = v_dot(zoom.at, view.right), p.centre_y = v_dot(zoom.at, view.up);
        extent_x = extent_y = zoom.size;
    }
    int left = square ? 64 : 24, top = 34, foot = square ? 40 : 24;
    double room_x = w - left - 24, room_y = h - top - foot;
    p.scale = fmin(room_x / fmax(extent_x * 1.04, 1e-6), room_y / fmax(extent_y * 1.04, 1e-6));
    p.middle_x = left + room_x / 2, p.middle_y = top + room_y / 2;

    Scene scene = {};
    Outlines lines = {};
    bool drawn = false;
    for (int i = 0; i < body_count; i++) {
        Occ shape = bodies[i].shape;
        if (view.axis >= 0) {
            if (!cut_half(a, shape, view.axis, view.at, &shape, err)) return false;
            if (!shape) continue;
        }
        if (!add_body(a, shape, &bodies[i], &view, &p, &scene, err) ||
            !outlines_of(a, shape, 1.5 / p.scale, &lines, err))
            return false;
        drawn = true;
    }

    Raster r = {w * SHARPER, h * SHARPER, nullptr, nullptr};
    if (drawn) {
        size_t pixels = (size_t)r.w * (size_t)r.h;
        r.nearest = NEW_N(a, double, pixels);
        r.owner = NEW_N(a, int32_t, pixels);
        for (size_t i = 0; i < pixels; i++) r.nearest[i] = -INFINITY, r.owner[i] = -1;
        rasterise(&scene, &r);
        Image big = image_of(a, r.w, r.h);
        for (size_t i = 0; i < pixels; i++)
            if (r.owner[i] >= 0) memcpy(big.pixels + 3 * i, scene.tris.items[r.owner[i]].colour.c, 3);
        draw_outlines(&big, &r, &p, &lines);
        scale_down(a, &big, img);
        if (view.axis < 0) draw_labels(font, img, &view, &p, &r, marks);
    }

    static const Rgb title_ink = {{20, 20, 20}}, frame = {{190, 190, 190}};
    fill(img, 0, 0, w, top - 6, WHITE);
    Str title = view.axis >= 0 ? str_fmt(a, "cut at %.*s, seen from %s", STR_ARG(name), view.seen_from) : name;
    text(font, img, 12, 6, title, LARGE, "la", title_ink);
    if (square)
        draw_rulers(a, font, img, &view, &p, room_x, room_y, left, top, foot);
    else
        draw_axes(a, font, img, &view, p.scale, fmax(extent_x, extent_y));
    fill(img, 0, 0, w - 1, 0, frame);
    fill(img, 0, h - 1, w - 1, h - 1, frame);
    fill(img, 0, 0, 0, h - 1, frame);
    fill(img, w - 1, 0, w - 1, h - 1, frame);
    return true;
}

bool picture_json(Arena *a, Occ part, const StrList *views, const Occ *others, int other_count, CadZoom zoom, Json *out,
                  Err *err) {
    if (views->len < 1 || views->len > MAX_VIEWS) return fail(a, err, 0, "give 1 to 4 views");
    if (!part || other_count < 0) return fail(a, err, 0, "there is nothing to draw");
    int body_count = 1 + other_count;
    Body *bodies = NEW_N(a, Body, (size_t)body_count);
    bodies[0] = (Body){part, PART, CUT};
    for (int i = 0; i < other_count; i++) bodies[i + 1] = (Body){others[i], CONTEXT, CONTEXT_CUT};

    // Labels are a help; a picture without them is still one.
    Features marks = {};
    Err unlabelled = {};
    if (!features_of(a, part, &marks, &unlabelled) || marks.found.len > MAX_LABELLED) marks = (Features){};

    int columns = views->len == 1 ? 1 : 2;
    int w = columns == 1 ? 1000 : 740, h = columns == 1 ? 800 : 600;
    int rows = ((int)views->len + columns - 1) / columns;
    Image sheet = image_of(a, w * columns, h * rows);
    const Font *font = font_default(a);
    Arena *work = arena_new();
    for (size_t i = 0; i < views->len; i++) {
        arena_reset(work);
        Image one = image_of(work, w, h);
        Err failed = {};
        if (!tile(work, font, bodies, body_count, views->items[i], zoom, &marks, &one, &failed)) {
            fail(a, err, failed.kind, "%.*s", STR_ARG(failed.msg));
            arena_free(work);
            return false;
        }
        size_t x = (i % (size_t)columns) * (size_t)w, y = (i / (size_t)columns) * (size_t)h;
        for (int row = 0; row < h; row++)
            memcpy(sheet.pixels + 3 * ((y + (size_t)row) * sheet.width + x), one.pixels + 3 * (size_t)row * (size_t)w,
                   3 * (size_t)w);
    }
    arena_free(work);

    Str png = png_encode_palette(a, &sheet, 128);
    *out = json_obj();
    json_set(a, out, "mime_type", json_lit("image/png"));
    json_set(a, out, "data", json_from_str(base64_encode(a, png)));
    return true;
}
