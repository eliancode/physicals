// The letters are Aileron Regular by Sora Sagano, taken from Pillow, which embeds it. Its name table gives the licence
// as "No Rights Reserved."
#include "cad/font.h"

#include <math.h>

static const unsigned char AILERON[] = {
#embed "aileron.ttf"
};
static const unsigned char AILERON_HINTS[] = {
#embed "aileron.hints"
};

enum { MAX_POINTS = 4096, MAX_DEPTH = 5, MAX_SIZE = 512, MAX_TEXT = 512 };

struct Font {
    Str glyf, loca, hmtx, cmap, hints; // cmap: the format 4 subtable
    int glyphs, upem, metrics;         // metrics: entries of hmtx that have an advance
    int ascender, descender;           // font units, up is positive
    bool long_loca;
};

// ---- reading --------------------------------------------------------------------------------------------------------
// Every read is checked: past the end gives 0, which every caller treats as "nothing there".
static uint32_t u8(Str d, size_t at) { return at < d.len ? (uint8_t)d.ptr[at] : 0; }
static uint32_t u16(Str d, size_t at) { return u8(d, at) << 8 | u8(d, at + 1); }
static int s16(Str d, size_t at) { return (int16_t)u16(d, at); }
static uint32_t u32(Str d, size_t at) { return u16(d, at) << 16 | u16(d, at + 2); }

static Str table(Str ttf, const char *tag) {
    uint32_t count = u16(ttf, 4);
    for (uint32_t i = 0; i < count; i++) {
        size_t record = 12 + 16 * (size_t)i;
        if (record + 16 > ttf.len) break;
        if (memcmp(ttf.ptr + record, tag, 4) != 0) continue;
        size_t offset = u32(ttf, record + 8), length = u32(ttf, record + 12);
        if (offset > ttf.len || length > ttf.len - offset) return STR_NONE;
        return (Str){ttf.ptr + offset, length};
    }
    return STR_NONE;
}

bool font_open(Arena *a, Str ttf, Str hints, const Font **out, Err *err) {
    Font *f = NEW(a, Font);
    Str head = table(ttf, "head"), hhea = table(ttf, "hhea"), maxp = table(ttf, "maxp"), cmap = table(ttf, "cmap");
    f->glyf = table(ttf, "glyf");
    f->loca = table(ttf, "loca");
    f->hmtx = table(ttf, "hmtx");
    f->hints = hints;
    if (head.len < 54 || hhea.len < 36 || maxp.len < 6 || cmap.len < 4 || !str_is_some(f->glyf) ||
        !str_is_some(f->loca) || !str_is_some(f->hmtx))
        return fail(a, err, 0, "not a TrueType font");
    f->upem = (int)u16(head, 18);
    f->long_loca = u16(head, 50) != 0;
    f->ascender = s16(hhea, 4);
    f->descender = s16(hhea, 6);
    f->metrics = (int)u16(hhea, 34);
    f->glyphs = (int)u16(maxp, 4);
    if (f->upem < 16 || f->metrics < 1 || f->glyphs < 1) return fail(a, err, 0, "not a TrueType font");
    for (uint32_t i = 0; i < u16(cmap, 2) && !str_is_some(f->cmap); i++) {
        uint32_t platform = u16(cmap, 4 + 8 * (size_t)i), encoding = u16(cmap, 6 + 8 * (size_t)i);
        size_t at = u32(cmap, 8 + 8 * (size_t)i);
        bool unicode = platform == 0 || (platform == 3 && encoding == 1);
        if (unicode && at < cmap.len && u16(cmap, at) == 4) f->cmap = str_from_pos(cmap, at);
    }
    if (!str_is_some(f->cmap)) return fail(a, err, 0, "the font has no Unicode character map");
    *out = f;
    return true;
}

const Font *font_default(Arena *a) {
    const Font *f = nullptr;
    Err err = {};
    if (!font_open(a, (Str){(const char *)AILERON, sizeof AILERON},
                   (Str){(const char *)AILERON_HINTS, sizeof AILERON_HINTS}, &f, &err))
        die("the built-in font cannot be read: %.*s", STR_ARG(err.msg));
    return f;
}

static int glyph_of(const Font *f, uint32_t c) {
    Str m = f->cmap;
    size_t segments = u16(m, 6) / 2;
    size_t ends = 14, starts = 16 + 2 * segments, deltas = starts + 2 * segments, offsets = deltas + 2 * segments;
    if (c > 0xFFFF || offsets + 2 * segments > m.len) return 0;
    for (size_t i = 0; i < segments; i++) {
        if (u16(m, ends + 2 * i) < c) continue;
        uint32_t start = u16(m, starts + 2 * i);
        if (start > c) return 0;
        uint32_t delta = u16(m, deltas + 2 * i), offset = u16(m, offsets + 2 * i), glyph = 0;
        if (offset == 0)
            glyph = (c + delta) & 0xFFFF;
        else {
            glyph = u16(m, offsets + 2 * i + offset + 2 * (size_t)(c - start));
            if (glyph != 0) glyph = (glyph + delta) & 0xFFFF;
        }
        return glyph < (uint32_t)f->glyphs ? (int)glyph : 0;
    }
    return 0;
}

// ---- outlines -------------------------------------------------------------------------------------------------------
typedef struct Dot {
    double x, y; // font units, then pixels
    bool on;     // on the curve
    bool last;   // of its contour
} Dot;
typedef LIST(Dot) DotList;

static Str glyph_data(const Font *f, int glyph) {
    size_t from = 0, to = 0;
    if (glyph < 0 || glyph >= f->glyphs) return STR_NONE;
    if (f->long_loca) {
        if (4 * (size_t)glyph + 8 > f->loca.len) return STR_NONE;
        from = u32(f->loca, 4 * (size_t)glyph);
        to = u32(f->loca, 4 * (size_t)glyph + 4);
    } else {
        if (2 * (size_t)glyph + 4 > f->loca.len) return STR_NONE;
        from = 2 * (size_t)u16(f->loca, 2 * (size_t)glyph);
        to = 2 * (size_t)u16(f->loca, 2 * (size_t)glyph + 2);
    }
    if (from >= to || to > f->glyf.len) return STR_NONE;
    return (Str){f->glyf.ptr + from, to - from};
}

static bool simple_glyph(Arena *a, Str g, int contours, DotList *out) {
    size_t at = 10 + 2 * (size_t)contours;
    int count = 0;
    for (int i = 0; i < contours; i++) {
        int end = (int)u16(g, 10 + 2 * (size_t)i);
        if (end < count) return false;
        count = end + 1;
    }
    if (count > MAX_POINTS || out->len + (size_t)count > MAX_POINTS) return false;
    at += 2 + u16(g, at); // the instructions
    uint8_t *flags = NEW_N(a, uint8_t, (size_t)count);
    for (int i = 0; i < count;) {
        if (at >= g.len) return false;
        uint8_t flag = (uint8_t)u8(g, at++);
        int repeat = flag & 8 ? (int)u8(g, at++) : 0;
        for (int k = 0; k <= repeat && i < count; k++) flags[i++] = flag;
    }
    size_t first = out->len;
    int x = 0, y = 0;
    for (int i = 0; i < count; i++) {
        if (flags[i] & 2)
            x += flags[i] & 16 ? (int)u8(g, at) : -(int)u8(g, at), at += 1;
        else if (!(flags[i] & 16))
            x += s16(g, at), at += 2;
        list_push(a, out, (Dot){x, 0, (flags[i] & 1) != 0, false});
    }
    for (int i = 0; i < count; i++) {
        if (flags[i] & 4)
            y += flags[i] & 32 ? (int)u8(g, at) : -(int)u8(g, at), at += 1;
        else if (!(flags[i] & 32))
            y += s16(g, at), at += 2;
        out->items[first + (size_t)i].y = y;
    }
    if (at > g.len) return false;
    for (int i = 0; i < contours; i++) out->items[first + u16(g, 10 + 2 * (size_t)i)].last = true;
    return true;
}

// The points of a glyph, composites put together. `budget` bounds the parts of a glyph that names itself again and
// again.
static bool outline(Arena *a, const Font *f, int glyph, int depth, int *budget, DotList *out) {
    Str g = glyph_data(f, glyph);
    if (!str_is_some(g)) return true; // a space
    if (g.len < 10) return false;
    int contours = s16(g, 0);
    if (contours >= 0) return simple_glyph(a, g, contours, out);
    if (depth >= MAX_DEPTH) return false;
    size_t at = 10, parent = out->len;
    for (bool more = true; more;) {
        if (at + 4 > g.len || --*budget < 0) return false;
        uint32_t flags = u16(g, at);
        int part = (int)u16(g, at + 2);
        at += 4;
        int arg1 = 0, arg2 = 0;
        if (flags & 1) {
            arg1 = (int)u16(g, at), arg2 = (int)u16(g, at + 2);
            at += 4;
        } else {
            arg1 = (int)u8(g, at), arg2 = (int)u8(g, at + 1);
            at += 2;
        }
        double xx = 1, yx = 0, xy = 0, yy = 1;
        if (flags & 8) {
            xx = yy = s16(g, at) / 16384.0, at += 2;
        } else if (flags & 64) {
            xx = s16(g, at) / 16384.0, yy = s16(g, at + 2) / 16384.0, at += 4;
        } else if (flags & 128) {
            xx = s16(g, at) / 16384.0, yx = s16(g, at + 2) / 16384.0;
            xy = s16(g, at + 4) / 16384.0, yy = s16(g, at + 6) / 16384.0, at += 8;
        }
        size_t first = out->len;
        if (!outline(a, f, part, depth + 1, budget, out)) return false;
        for (size_t i = first; i < out->len; i++) {
            Dot *d = &out->items[i];
            double x = d->x, y = d->y;
            d->x = xx * x + xy * y;
            d->y = yx * x + yy * y;
        }
        double dx = 0, dy = 0;
        if (flags & 2) { // the arguments are an offset
            dx = flags & 1 ? (int16_t)arg1 : (int8_t)arg1;
            dy = flags & 1 ? (int16_t)arg2 : (int8_t)arg2;
        } else { // or two points that must meet: one of the glyph so far, one of this part
            size_t whole = parent + (size_t)arg1, own = first + (size_t)arg2;
            if (whole >= first || own >= out->len) return false;
            dx = out->items[whole].x - out->items[own].x;
            dy = out->items[whole].y - out->items[own].y;
        }
        for (size_t i = first; i < out->len; i++) out->items[i].x += dx, out->items[i].y += dy;
        more = flags & 32;
    }
    return true;
}

// Where the hints of a glyph at a size are, and how many points they move. STR_NONE when there are none.
static Str hints_of(const Font *f, int size, int glyph, int *advance) {
    Str h = f->hints;
    if (h.len < 5 || memcmp(h.ptr, "AHNT", 4) != 0) return STR_NONE;
    size_t at = 5;
    for (uint32_t s = 0; s < u8(h, 4); s++) {
        int pixels = (int)u8(h, at), count = (int)(u8(h, at + 1) | u8(h, at + 2) << 8);
        at += 3;
        for (int g = 0; g < count; g++) {
            if (at + 3 > h.len) return STR_NONE;
            int width = (int)u8(h, at);
            size_t points = u8(h, at + 1) | u8(h, at + 2) << 8;
            at += 3;
            if (2 * points > h.len - at) return STR_NONE;
            if (pixels == size && g == glyph) {
                *advance = width;
                return (Str){h.ptr + at, 2 * points};
            }
            at += 2 * points;
        }
    }
    return STR_NONE;
}

// The outline in pixels around the pen, up positive, and the advance. False: nothing to draw for this glyph.
static bool placed_glyph(Arena *a, const Font *f, int size, int glyph, DotList *out, int *advance) {
    int hinted_advance = 0, budget = 64;
    Str moves = hints_of(f, size, glyph, &hinted_advance);
    int row = MIN(glyph, f->metrics - 1);
    int units = (int)u16(f->hmtx, 4 * (size_t)row);
    *advance = str_is_some(moves) ? hinted_advance : (int)floor((double)units * size / f->upem + 0.5);
    if (!outline(a, f, glyph, 0, &budget, out)) return false;
    bool hinted = str_is_some(moves) && moves.len == 2 * out->len;
    for (size_t i = 0; i < out->len; i++) {
        Dot *d = &out->items[i];
        // in 1/64 px, as FreeType holds them
        double x = floor(d->x * size * 64 / f->upem + 0.5), y = floor(d->y * size * 64 / f->upem + 0.5);
        if (hinted) x += (int8_t)moves.ptr[2 * i], y += (int8_t)moves.ptr[2 * i + 1];
        d->x = x / 64;
        d->y = y / 64;
    }
    return true;
}

// ---- lines ----------------------------------------------------------------------------------------------------------
typedef struct Point {
    double x, y;
} Point;
typedef struct Segment {
    Point a, b;
} Segment;
typedef LIST(Segment) SegmentList;

static void add_line(Arena *a, SegmentList *out, Point from, Point to) {
    if (from.x != to.x || from.y != to.y) list_push(a, out, (Segment){from, to});
}

static Point middle(Point a, Point b) { return (Point){(a.x + b.x) / 2, (a.y + b.y) / 2}; }

static void add_curve(Arena *a, SegmentList *out, Point from, Point control, Point to) {
    // The curve is at most this far from its chord; n pieces divide the distance by n * n.
    double bend = hypot(from.x - 2 * control.x + to.x, from.y - 2 * control.y + to.y) / 4;
    int n = bend > 1e4 ? 100 : 1 + (int)sqrt(bend * 100);
    Point last = from;
    for (int i = 1; i <= n; i++) {
        double t = (double)i / n, u = 1 - t;
        Point next = {u * u * from.x + 2 * u * t * control.x + t * t * to.x,
                      u * u * from.y + 2 * u * t * control.y + t * t * to.y};
        add_line(a, out, last, next);
        last = next;
    }
}

// The outline as line segments with y down, the pen at (pen_x, baseline).
static void flatten(Arena *a, const DotList *dots, double pen_x, double baseline, SegmentList *out) {
    for (size_t first = 0, end = 0; first < dots->len; first = end) {
        end = first + 1;
        while (end < dots->len && !dots->items[end - 1].last) end++;
        size_t n = end - first;
        const Dot *d = dots->items + first;
#define AT(i) ((Point){pen_x + d[(i) % n].x, baseline - d[(i) % n].y})
        // Start on the curve: a contour may begin with a control point, or have no point on the curve at all.
        size_t start = 0;
        while (start < n && !d[start].on) start++;
        Point from = start < n ? AT(start) : middle(AT(0), AT(n - 1));
        if (start == n) start = n - 1;
        Point origin = from, control = from;
        bool pending = false;
        for (size_t k = 1; k <= n; k++) {
            size_t i = start + k;
            Point p = AT(i);
            if (d[i % n].on) {
                if (pending)
                    add_curve(a, out, from, control, p);
                else
                    add_line(a, out, from, p);
                from = p;
                pending = false;
            } else {
                if (pending) {
                    Point half = middle(control, p);
                    add_curve(a, out, from, control, half);
                    from = half;
                }
                control = p;
                pending = true;
            }
        }
        if (pending)
            add_curve(a, out, from, control, origin);
        else
            add_line(a, out, from, origin);
#undef AT
    }
}

// ---- coverage -------------------------------------------------------------------------------------------------------
typedef struct Mask {
    int x, y, w, h; // where it lies on the picture
    uint8_t *alpha;
} Mask;

// Every line adds, to the cells it crosses, the area it cuts off to its right; a running sum along a row then is how
// much of each pixel is inside. Lines must lie within [0, w] across.
static void accumulate(float *cells, int stride, int h, Segment s) {
    if (s.a.y == s.b.y) return;
    double sign = 1;
    if (s.a.y > s.b.y) {
        Point swap = s.a;
        s.a = s.b, s.b = swap;
        sign = -1;
    }
    double slope = (s.b.x - s.a.x) / (s.b.y - s.a.y), x = s.a.x;
    if (s.a.y < 0) x -= s.a.y * slope;
    for (int y = (int)MAX(floor(s.a.y), 0); y < h && y < s.b.y; y++) {
        double dy = MIN(y + 1, s.b.y) - MAX(y, s.a.y);
        double next = x + slope * dy, d = dy * sign;
        double x0 = MIN(x, next), x1 = MAX(x, next);
        x0 = x0 < 0 ? 0 : x0; // rounding
        double left = floor(x0), right = ceil(x1);
        int from = (int)left, to = (int)right;
        float *row = cells + (size_t)y * (size_t)stride;
        if (to <= from + 1) {
            double mid = (x + next) / 2 - left;
            row[from] += (float)(d - d * mid);
            row[from + 1] += (float)(d * mid);
        } else {
            double per = 1 / (x1 - x0), head = x0 - left, tail = x1 - right + 1;
            double a0 = per * (1 - head) * (1 - head) / 2, am = per * tail * tail / 2;
            row[from] += (float)(d * a0);
            if (to == from + 2)
                row[from + 1] += (float)(d * (1 - a0 - am));
            else {
                double a1 = per * (1.5 - head);
                row[from + 1] += (float)(d * (a1 - a0));
                for (int i = from + 2; i < to - 1; i++) row[i] += (float)(d * per);
                double a2 = a1 + (to - from - 3) * per;
                row[to - 1] += (float)(d * (1 - a2 - am));
            }
            row[to] += (float)(d * am);
        }
        x = next;
    }
}

static double distance_to(Point p, Segment s) {
    double dx = s.b.x - s.a.x, dy = s.b.y - s.a.y;
    double t = ((p.x - s.a.x) * dx + (p.y - s.a.y) * dy) / (dx * dx + dy * dy);
    t = t < 0 ? 0 : t > 1 ? 1 : t;
    return hypot(p.x - s.a.x - t * dx, p.y - s.a.y - t * dy);
}

// The pixels a glyph covers, grown by `border`. False when there is nothing, or too much to be a letter.
static bool cover(Arena *a, const SegmentList *lines, int border, Mask *out) {
    if (lines->len == 0) return false;
    double lo_x = INFINITY, lo_y = INFINITY, hi_x = -INFINITY, hi_y = -INFINITY;
    for (size_t i = 0; i < lines->len; i++) {
        Segment s = lines->items[i];
        lo_x = fmin(lo_x, fmin(s.a.x, s.b.x)), hi_x = fmax(hi_x, fmax(s.a.x, s.b.x));
        lo_y = fmin(lo_y, fmin(s.a.y, s.b.y)), hi_y = fmax(hi_y, fmax(s.a.y, s.b.y));
    }
    if (!(lo_x > -1e6 && hi_x < 1e6 && lo_y > -1e6 && hi_y < 1e6)) return false;
    out->x = (int)floor(lo_x) - border;
    out->y = (int)floor(lo_y) - border;
    out->w = (int)ceil(hi_x) + border - out->x;
    out->h = (int)ceil(hi_y) + border - out->y;
    if (out->w <= 0 || out->h <= 0 || out->w > 4 * MAX_SIZE || out->h > 4 * MAX_SIZE) return false;
    int stride = out->w + 2;
    float *cells = NEW_N(a, float, (size_t)stride *(size_t)out->h);
    for (size_t i = 0; i < lines->len; i++) {
        Segment s = lines->items[i];
        s.a.x -= out->x, s.b.x -= out->x, s.a.y -= out->y, s.b.y -= out->y;
        accumulate(cells, stride, out->h, s);
    }
    out->alpha = NEW_N(a, uint8_t, (size_t)out->w *(size_t)out->h);
    for (int y = 0; y < out->h; y++) {
        double inside = 0;
        for (int x = 0; x < out->w; x++) {
            inside += cells[(size_t)y * (size_t)stride + (size_t)x];
            double v = fabs(inside) * 256 + 1e-3; // FreeType's rounding: down, from 256 steps
            out->alpha[(size_t)y * (size_t)out->w + (size_t)x] = v >= 255 ? 255 : (uint8_t)v;
        }
    }
    if (border <= 0) return true;
    // The border: a pixel is covered by how far its middle is within `border` of the outline.
    for (int y = 0; y < out->h; y++)
        for (int x = 0; x < out->w; x++) {
            uint8_t *cell = &out->alpha[(size_t)y * (size_t)out->w + (size_t)x];
            Point p = {out->x + x + 0.5, out->y + y + 0.5};
            double nearest = INFINITY;
            for (size_t i = 0; i < lines->len && *cell < 255; i++)
                nearest = fmin(nearest, distance_to(p, lines->items[i]));
            double v = (border + 0.5 - nearest) * 255;
            if (v > *cell) *cell = v >= 255 ? 255 : (uint8_t)v;
        }
    return true;
}

// ---- text -----------------------------------------------------------------------------------------------------------
int font_width(const Font *f, Str text, int size) {
    Arena *a = arena_new();
    int width = 0;
    size_t pos = 0;
    for (int n = 0; pos < text.len && n < MAX_TEXT; n++) {
        DotList dots = {};
        int advance = 0;
        placed_glyph(a, f, size, glyph_of(f, utf8_next(text, &pos)), &dots, &advance);
        width += advance;
        arena_reset(a);
    }
    arena_free(a);
    return width;
}

static unsigned div255(unsigned v) {
    v += 128;
    return ((v >> 8) + v) >> 8;
}

// `text_mask` collects the glyphs of one string as Pillow does (over one another) before they go on the picture.
static void text_mask(const Font *f, Str text, int size, int pen_x, int baseline, int border, Mask *all) {
    Arena *a = arena_new();
    size_t pos = 0;
    for (int n = 0; pos < text.len && n < MAX_TEXT; n++) {
        DotList dots = {};
        int advance = 0;
        Mask m = {};
        SegmentList lines = {};
        if (placed_glyph(a, f, size, glyph_of(f, utf8_next(text, &pos)), &dots, &advance)) {
            flatten(a, &dots, pen_x, baseline, &lines);
            if (cover(a, &lines, border, &m))
                for (int y = MAX(m.y, all->y); y < MIN(m.y + m.h, all->y + all->h); y++)
                    for (int x = MAX(m.x, all->x); x < MIN(m.x + m.w, all->x + all->w); x++) {
                        unsigned src = m.alpha[(size_t)(y - m.y) * (size_t)m.w + (size_t)(x - m.x)];
                        uint8_t *to = &all->alpha[(size_t)(y - all->y) * (size_t)all->w + (size_t)(x - all->x)];
                        unsigned both = src + div255(*to * (255 - src));
                        *to = (uint8_t)MIN(both, 255U);
                    }
        }
        pen_x += advance;
        arena_reset(a);
    }
    arena_free(a);
}

static void paint(Image *img, const Mask *m, const uint8_t colour[3]) {
    for (int y = 0; y < m->h; y++)
        for (int x = 0; x < m->w; x++) {
            unsigned alpha = m->alpha[(size_t)y * (size_t)m->w + (size_t)x];
            if (!alpha) continue;
            uint8_t *p = img->pixels + 3 * ((size_t)(m->y + y) * img->width + (size_t)(m->x + x));
            for (int c = 0; c < 3; c++) p[c] = (uint8_t)div255(p[c] * (255 - alpha) + colour[c] * alpha);
        }
}

// The whole pixel Pillow starts at for a coordinate: the whole part, and the fraction rounded in 1/64 px.
static int whole(double v, bool up) {
    double units = trunc(v), part = round((v - units) * 64);
    int extra = up ? (int)floor((part + 32) / 64) : -(int)floor((32 - part) / 64);
    return (int)units + extra;
}

void font_draw(const Font *f, Image *img, double x, double y, Str text, TextStyle style) {
    if (style.size < 1 || style.size > MAX_SIZE || img->channels != 3 || !(fabs(x) < 1e6 && fabs(y) < 1e6)) return;
    int width = font_width(f, text, style.size);
    double scale = (double)style.size / f->upem;
    int ascender = (int)ceil(f->ascender * scale), descender = (int)floor(f->descender * scale);
    int across = 0, down = ascender;
    if (style.anchor[0] == 'm') across = (width + 1) / 2;
    if (style.anchor[0] == 'r') across = width;
    if (style.anchor[1] == 'm') down = (int)floor((ascender + descender + 1) / 2.0);
    if (style.anchor[1] == 's') down = 0;
    int pen_x = whole(x, true) - across, baseline = whole(y, false) + down;

    Arena *a = arena_new();
    // Room for any letter around the line, cut to the picture.
    int room = 2 * style.size + style.outline;
    Mask all = {pen_x - room, baseline - ascender - room, width + 2 * room, ascender - descender + 2 * room, nullptr};
    int right = MIN(all.x + all.w, (int)img->width), bottom = MIN(all.y + all.h, (int)img->height);
    all.x = MAX(all.x, 0), all.y = MAX(all.y, 0);
    all.w = right - all.x, all.h = bottom - all.y;
    if (all.w > 0 && all.h > 0) {
        all.alpha = NEW_N(a, uint8_t, (size_t)all.w *(size_t)all.h);
        if (style.outline > 0) {
            text_mask(f, text, style.size, pen_x, baseline, MIN(style.outline, 64), &all);
            paint(img, &all, style.outline_colour);
            memset(all.alpha, 0, (size_t)all.w * (size_t)all.h);
        }
        text_mask(f, text, style.size, pen_x, baseline, 0, &all);
        paint(img, &all, style.colour);
    }
    arena_free(a);
}
