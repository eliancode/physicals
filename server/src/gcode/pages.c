// The G-code preview: layers of extrusion paths and travel moves, cut into pages of JSON.
#include "gcode/gcode.h"

#include <math.h>

#define BED_JSON "\"bed\":{\"x\":256,\"y\":256}"
// Target size of one page in bytes (the MCP result limit is ~200 KB). Whole layers only.
#define PAGE_BUDGET 180000
// Extrusion points closer than this to the previous kept point are dropped.
#define MIN_POINT_GAP_MM 0.3

typedef enum PathType { PATH_WALL, PATH_INFILL, PATH_SUPPORT, PATH_TRAVEL, PATH_OTHER } PathType;
static const char *const PATH_NAMES[] = {"wall", "infill", "support", "travel", "other"};

typedef struct Point {
    double x, y;
} Point;
typedef struct Path {
    PathType type;
    size_t first, count;
} Path;
// A layer's paths are contiguous: a path is only ever added to the last layer.
typedef struct Layer {
    double z;
    size_t first_path, path_count;
} Layer;

typedef struct Parser {
    Arena *a;
    bool comment_layers; // the file has `;LAYER_CHANGE`; otherwise a layer starts at each new Z
    bool abs_xyz, abs_e;
    double pos[3], e;
    PathType kind;
    LIST(Point) points;
    LIST(Path) paths;
    LIST(Layer) layers;
    bool open; // the points from `open_first` on are an unfinished path of type `open_type`
    PathType open_type;
    size_t open_first;
} Parser;

typedef struct Words {
    OptF64 x, y, z, e;
} Words;

// ---- numbers
// ---------------------------------------------------------------------------------------------------------

void preview_number(Buf *out, double v) {
    // A multiple of 0.001 below 1e12 has at most 15 digits, so those digits are the shortest that read back.
    if (v > -1e12 && v < 1e12) {
        int64_t n = llround(v * 1000.0);
        if ((double)n / 1000.0 == v && !(n == 0 && signbit(v))) {
            char text[32];
            char *end = text + sizeof(text), *p = end;
            uint64_t m = n < 0 ? (uint64_t)-n : (uint64_t)n;
            unsigned frac = (unsigned)(m % 1000);
            m /= 1000;
            int digits = 3;
            while (digits > 1 && frac % 10 == 0) {
                frac /= 10;
                digits--;
            }
            while (digits--) {
                *--p = (char)('0' + frac % 10);
                frac /= 10;
            }
            *--p = '.';
            do {
                *--p = (char)('0' + m % 10);
                m /= 10;
            } while (m);
            if (n < 0) *--p = '-';
            buf_add(out, p, (size_t)(end - p));
            return;
        }
    }
    JsonWriter w = jw_text(out);
    jw_f64(&w, v);
}

// Rounds to a grid and drops the sign of zero, so JSON never shows `-0.0`.
static double round_to(double v, double scale) { return round(v * scale) / scale + 0.0; }

// ---- paths
// -----------------------------------------------------------------------------------------------------------

// Thins the points from `first` to the end (extrusion only; the last point always stays), rounds them to 0.01 mm and
// records them as a path of the last layer.
static void push_path(Parser *p, PathType type, size_t first) {
    Point *pts = p->points.items + first;
    size_t n = p->points.len - first;
    if (type != PATH_TRAVEL && n > 2) {
        size_t kept = 1;
        for (size_t i = 1; i < n; i++) {
            double dx = pts[i].x - pts[kept - 1].x, dy = pts[i].y - pts[kept - 1].y;
            if (i == n - 1 || sqrt(dx * dx + dy * dy) >= MIN_POINT_GAP_MM) pts[kept++] = pts[i];
        }
        n = kept;
        p->points.len = first + n;
    }
    for (size_t i = 0; i < n; i++) pts[i] = (Point){round_to(pts[i].x, 100.0), round_to(pts[i].y, 100.0)};
    if (!p->layers.len) {
        p->points.len = first;
        return;
    }
    list_push(p->a, &p->paths, (Path){type, first, n});
    p->layers.items[p->layers.len - 1].path_count++;
}

static void close_path(Parser *p) {
    if (!p->open) return;
    p->open = false;
    push_path(p, p->open_type, p->open_first);
}

static void new_layer(Parser *p, double z) { list_push(p->a, &p->layers, (Layer){z, p->paths.len, 0}); }

static void extrude(Parser *p, const double from[3], const double to[3]) {
    if (!p->comment_layers) {
        bool same_z = p->layers.len && fabs(p->layers.items[p->layers.len - 1].z - to[2]) < 1e-6;
        if (!same_z) {
            close_path(p);
            new_layer(p, to[2]);
        }
    }
    if (!p->layers.len) return; // moves before the first layer (start G-code) are dropped
    if (!p->open || p->open_type != p->kind) {
        close_path(p);
        p->open = true;
        p->open_type = p->kind;
        p->open_first = p->points.len;
        list_push(p->a, &p->points, (Point){from[0], from[1]});
    }
    list_push(p->a, &p->points, (Point){to[0], to[1]});
}

static void travel(Parser *p, const double from[3], const double to[3]) {
    if (!p->layers.len) return;
    close_path(p);
    size_t first = p->points.len;
    list_push(p->a, &p->points, (Point){from[0], from[1]});
    list_push(p->a, &p->points, (Point){to[0], to[1]});
    push_path(p, PATH_TRAVEL, first);
}

static void motion(Parser *p, const Words *w) {
    double old[3], now[3];
    const OptF64 word[3] = {w->x, w->y, w->z};
    for (int axis = 0; axis < 3; axis++) {
        old[axis] = now[axis] = p->pos[axis];
        if (word[axis].has) now[axis] = p->abs_xyz ? word[axis].v : old[axis] + word[axis].v;
        p->pos[axis] = now[axis];
    }
    double de = 0.0;
    if (w->e.has) {
        double e = p->abs_e ? w->e.v : p->e + w->e.v;
        de = e - p->e;
        p->e = e;
    }
    if (!(fabs(now[0] - old[0]) > 1e-9 || fabs(now[1] - old[1]) > 1e-9)) return;
    if (de > 0.0)
        extrude(p, old, now);
    else
        travel(p, old, now);
}

// ---- lines
// -----------------------------------------------------------------------------------------------------------

// Rust's split_ascii_whitespace: no vertical tab.
static bool next_token(Str *rest, Str *token) {
    size_t i = 0;
    while (i < rest->len && memchr(" \t\n\f\r", rest->ptr[i], 5)) i++;
    size_t from = i;
    while (i < rest->len && !memchr(" \t\n\f\r", rest->ptr[i], 5)) i++;
    *token = str_sub(*rest, from, i);
    *rest = str_from_pos(*rest, i);
    return token->len > 0;
}

static char upper(char c) { return c >= 'a' && c <= 'z' ? (char)(c - 'a' + 'A') : c; }

// The X/Y/Z/E words of a motion or G92 line. Words that are not finite numbers are ignored.
static Words words(Str rest) {
    Words w = {};
    for (Str token; next_token(&rest, &token);) {
        OptF64 *slot;
        switch (upper(token.ptr[0])) {
        case 'X': slot = &w.x; break;
        case 'Y': slot = &w.y; break;
        case 'Z': slot = &w.z; break;
        case 'E': slot = &w.e; break;
        default: continue;
        }
        double v;
        if (str_to_f64(str_from_pos(token, 1), &v) && isfinite(v)) *slot = SOME(OptF64, v);
    }
    return w;
}

static bool has_text(Str s, const char *text) {
    size_t n = strlen(text);
    for (size_t i = 0; i + n <= s.len; i++) {
        size_t k = 0;
        while (k < n && upper(s.ptr[i + k]) == upper(text[k])) k++;
        if (k == n) return true;
    }
    return false;
}

static PathType classify(Str name) {
    if (has_text(name, "wall") || has_text(name, "bridge")) return PATH_WALL;
    if (has_text(name, "infill") || has_text(name, "surface")) return PATH_INFILL;
    if (has_text(name, "support")) return PATH_SUPPORT;
    return PATH_OTHER;
}

// A comment line without the `;`. False at the end-of-print marker.
static bool comment_line(Parser *p, Str c) {
    if (str_starts(c, S("EXECUTABLE_BLOCK_END"))) return false;
    if (str_starts(c, S("TYPE:"))) {
        p->kind = classify(str_trim(str_from_pos(c, 5)));
    } else if (str_starts(c, S("LAYER_CHANGE"))) {
        if (p->comment_layers) {
            close_path(p);
            new_layer(p, p->pos[2]);
        }
    } else if (str_starts(c, S("Z:"))) {
        double z;
        if (p->comment_layers && p->layers.len && str_to_f64(str_trim(str_from_pos(c, 2)), &z) && isfinite(z))
            p->layers.items[p->layers.len - 1].z = z;
    }
    return true;
}

static bool parse_line(Parser *p, Str line) {
    Str t = str_trim(line);
    while (str_starts(t, S("\xEF\xBB\xBF"))) t = str_from_pos(t, 3);
    if (!t.len) return true;
    if (t.ptr[0] == ';') return comment_line(p, str_trim(str_from_pos(t, 1)));
    ptrdiff_t semicolon = str_find_char(t, ';');
    Str rest = semicolon < 0 ? t : str_sub(t, 0, (size_t)semicolon);
    Str cmd;
    if (!next_token(&rest, &cmd)) return true;
    uint64_t number;
    if (!str_to_u64(str_from_pos(cmd, 1), &number) || number > UINT32_MAX) return true;
    char letter = upper(cmd.ptr[0]);
    if (letter == 'G') {
        if (number <= 3) {
            Words w = words(rest);
            motion(p, &w);
        } else if (number == 90) {
            p->abs_xyz = true;
        } else if (number == 91) {
            p->abs_xyz = false;
        } else if (number == 92) {
            Words w = words(rest);
            bool any = w.x.has || w.y.has || w.z.has || w.e.has;
            if (!any || w.x.has) p->pos[0] = w.x.has ? w.x.v : 0.0;
            if (!any || w.y.has) p->pos[1] = w.y.has ? w.y.v : 0.0;
            if (!any || w.z.has) p->pos[2] = w.z.has ? w.z.v : 0.0;
            if (!any || w.e.has) p->e = w.e.has ? w.e.v : 0.0;
        }
    } else if (letter == 'M') {
        if (number == 82) p->abs_e = true;
        if (number == 83) p->abs_e = false;
    }
    return true;
}

static void parse(Parser *p, Str gcode) {
    p->comment_layers = str_has(gcode, S(";LAYER_CHANGE"));
    p->abs_xyz = p->abs_e = true;
    p->kind = PATH_OTHER;
    for (Str rest = gcode, line; str_next_line(&rest, &line);)
        if (!parse_line(p, line)) break;
    close_path(p);
    // Trailing layers with nothing but travel (the end sequence) are not part of the print.
    while (p->layers.len) {
        const Layer *l = &p->layers.items[p->layers.len - 1];
        size_t i = 0;
        while (i < l->path_count && p->paths.items[l->first_path + i].type == PATH_TRAVEL) i++;
        if (i < l->path_count) break;
        p->layers.len--;
    }
}

// ---- pages
// -----------------------------------------------------------------------------------------------------------

static void layer_json(const Parser *p, size_t index, Buf *out) {
    const Layer *l = &p->layers.items[index];
    buf_fmt(out, "{\"index\":%zu,\"z\":", index);
    preview_number(out, round_to(l->z, 1000.0));
    buf_str(out, S(",\"paths\":["));
    for (size_t i = 0; i < l->path_count; i++) {
        const Path *path = &p->paths.items[l->first_path + i];
        buf_str(out, i ? S(",{\"t\":\"") : S("{\"t\":\""));
        buf_str(out, str_from(PATH_NAMES[path->type]));
        buf_str(out, S("\",\"pts\":["));
        for (size_t k = 0; k < path->count; k++) {
            const Point *point = &p->points.items[path->first + k];
            if (k) buf_char(out, ',');
            preview_number(out, point->x);
            buf_char(out, ',');
            preview_number(out, point->y);
        }
        buf_str(out, S("]}"));
    }
    buf_str(out, S("]}"));
}

void gcode_pages(Arena *a, Str gcode, PageList *out) {
    *out = (PageList){};
    Arena *scratch = arena_new();
    Parser p = {.a = scratch};
    parse(&p, gcode);

    size_t count = p.layers.len;
    Buf json = {};
    size_t *start = NEW_N(scratch, size_t, count + 1); // where each layer's JSON begins in `json`
    for (size_t i = 0; i < count; i++) {
        start[i] = json.len;
        layer_json(&p, i, &json);
    }
    start[count] = json.len;

    // Greedy grouping: a layer bigger than the budget goes alone.
    LIST(size_t) groups = {}; // the first layer of each page
    list_push(scratch, &groups, 0);
    size_t used = 0;
    for (size_t i = 0; i < count; i++) {
        size_t size = start[i + 1] - start[i];
        if (i > groups.items[groups.len - 1] && used + size + 1 > PAGE_BUDGET) {
            list_push(scratch, &groups, i);
            used = 0;
        }
        used += size + 1;
    }

    Buf page = {};
    for (size_t n = 0; n < groups.len; n++) {
        size_t from = groups.items[n], to = n + 1 < groups.len ? groups.items[n + 1] : count;
        page.len = 0;
        buf_fmt(&page, "{\"kind\":\"gcode\",\"page\":%zu,\"next_page\":", n);
        if (n + 1 < groups.len)
            buf_fmt(&page, "%zu", n + 1);
        else
            buf_str(&page, S("null"));
        buf_fmt(&page, ",\"layer_count\":%zu," BED_JSON ",\"layers\":[", count);
        for (size_t i = from; i < to; i++) {
            if (i > from) buf_char(&page, ',');
            buf_str(&page, str_sub(buf_view(&json), start[i], start[i + 1]));
        }
        buf_str(&page, S("]}"));
        list_push(a, out, str_dup(a, buf_view(&page)));
    }
    buf_free(&page);
    buf_free(&json);
    arena_free(scratch);
}

bool gcode_page(Arena *a, Str gcode, size_t page, Str *out, Err *err) {
    Arena *scratch = arena_new();
    PageList pages;
    gcode_pages(scratch, gcode, &pages);
    bool ok = page < pages.len;
    if (ok)
        *out = str_dup(a, pages.items[page]);
    else
        fail(a, err, 0, "page %zu does not exist (there are %zu)", page, pages.len);
    arena_free(scratch);
    return ok;
}
