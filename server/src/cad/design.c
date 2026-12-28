// The design card's file: a coarse mesh of every part with its face names and outlines, where the parts stand, the
// plans, and the named sizes read from the source.
#include "base/os.h"
#include "cad/internal.h"
#include "cad/occ_inspect.h"
#include <math.h>
#include <stdlib.h>

enum { MAX_TRIANGLES = 600000, MAX_NAMED_FACES = 1500, MAX_OUTLINED_FACES = 4000 };
enum { MAX_SIZES = 30, MAX_NOTE_CHARS = 80, MAX_NESTING = 64 };

// ---- named sizes ----------------------------------------------------------------------------------------------------

typedef enum TokenType { T_WORD, T_NUMBER, T_QUOTED, T_MARK } TokenType;
typedef struct Token {
    TokenType type;
    Str text;
    size_t end; // in the source
} Token;
typedef LIST(Token) Tokens;

static bool word_byte(char c) {
    return c == '_' || (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (unsigned char)c >= 0x80;
}

// Past a comment or a backslash at the end of a line, if one starts here.
static size_t skip_comment(Str s, size_t i) {
    if (i + 1 >= s.len || s.ptr[i] != '/') return i;
    if (s.ptr[i + 1] == '/') {
        for (i += 2; i < s.len && s.ptr[i] != '\n'; i++) {
            if (s.ptr[i] == '\\' && i + 1 < s.len && s.ptr[i + 1] == '\n') i++;
        }
        return i;
    }
    if (s.ptr[i + 1] == '*') {
        ptrdiff_t end = str_find(str_from_pos(s, i + 2), S("*/"));
        return end < 0 ? s.len : i + 2 + (size_t)end + 2;
    }
    return i;
}

static size_t skip_quoted(Str s, size_t i) {
    char quote = s.ptr[i++];
    for (; i < s.len && s.ptr[i] != quote && s.ptr[i] != '\n'; i++) {
        if (s.ptr[i] == '\\' && i + 1 < s.len) i++;
    }
    return i < s.len ? i + 1 : s.len;
}

// The words and marks of C source, without comments and without preprocessor lines.
static Tokens tokens_of(Arena *a, Str s) {
    Tokens out = {};
    bool line_start = true;
    for (size_t i = 0; i < s.len;) {
        char c = s.ptr[i];
        if (c == '\n') {
            line_start = true, i++;
        } else if (c == ' ' || c == '\t' || c == '\r' || c == '\f' || c == '\v' || c == '\\') {
            i++;
        } else if (skip_comment(s, i) != i) {
            i = skip_comment(s, i);
        } else if (c == '#' && line_start) {
            while (i < s.len && s.ptr[i] != '\n') {
                if (s.ptr[i] == '\\' && i + 1 < s.len)
                    i += s.ptr[i + 1] == '\r' && i + 2 < s.len ? 3 : 2;
                else if (skip_comment(s, i) != i)
                    i = skip_comment(s, i);
                else if (s.ptr[i] == '"' || s.ptr[i] == '\'')
                    i = skip_quoted(s, i);
                else
                    i++;
            }
        } else {
            Token token = {.type = T_MARK};
            size_t from = i;
            line_start = false;
            if (c == '"' || c == '\'') {
                token.type = T_QUOTED;
                i = skip_quoted(s, i);
            } else if ((c >= '0' && c <= '9') ||
                       (c == '.' && i + 1 < s.len && s.ptr[i + 1] >= '0' && s.ptr[i + 1] <= '9')) {
                // A preprocessing number: 1'000, 0x1p-3, 2.5e+4f.
                token.type = T_NUMBER;
                bool hex = i + 1 < s.len && c == '0' && (s.ptr[i + 1] == 'x' || s.ptr[i + 1] == 'X');
                for (i++; i < s.len; i++) {
                    char n = s.ptr[i], before = s.ptr[i - 1];
                    bool sign = (n == '+' || n == '-') &&
                                (hex ? before == 'p' || before == 'P' : before == 'e' || before == 'E');
                    if (!(word_byte(n) || n == '.' || n == '\'' || sign)) break;
                }
            } else if (word_byte(c)) {
                token.type = T_WORD;
                while (i < s.len && word_byte(s.ptr[i])) i++;
            } else {
                i++;
            }
            token.text = str_sub(s, from, i);
            token.end = i;
            list_push(a, &out, token);
        }
    }
    return out;
}

typedef struct Value {
    double v;
    bool whole; // the type C gives it is an integer
} Value;

typedef struct Symbol {
    Str name;
    Value value;
} Symbol;

typedef struct Reading {
    Arena *arena;
    Tokens tokens;
    size_t pos;
    int depth;
    LIST(Symbol) known;
} Reading;

static bool is_mark(const Reading *r, size_t at, char mark) {
    return at < r->tokens.len && r->tokens.items[at].type == T_MARK && r->tokens.items[at].text.ptr[0] == mark;
}

static bool number_of(Str text, Value *out) {
    char digits[80];
    size_t len = 0;
    for (size_t i = 0; i < text.len; i++) {
        if (text.ptr[i] == '\'') continue;
        if (len + 1 >= sizeof digits) return false;
        digits[len++] = text.ptr[i];
    }
    digits[len] = 0;
    bool hex = len > 1 && digits[0] == '0' && (digits[1] == 'x' || digits[1] == 'X');
    bool binary = len > 1 && digits[0] == '0' && (digits[1] == 'b' || digits[1] == 'B');
    bool floating = hex ? strpbrk(digits, ".pP") != nullptr : !binary && strpbrk(digits, ".eE") != nullptr;
    char *end = digits;
    const char *suffixes;
    if (floating) {
        out->v = strtod(digits, &end);
        suffixes = "fFlL";
    } else {
        const char *from = binary ? digits + 2 : digits;
        out->v = (double)strtoull(from, &end, binary ? 2 : hex ? 16 : digits[0] == '0' ? 8 : 10);
        suffixes = "uUlLzZ";
        if (end == from) return false;
    }
    out->whole = !floating;
    return end != digits && strspn(end, suffixes) == strlen(end);
}

static bool expression(Reading *r, Value *out);

static bool primary(Reading *r, Value *out) {
    if (r->pos >= r->tokens.len || ++r->depth > MAX_NESTING) return false;
    const Token *token = &r->tokens.items[r->pos++];
    bool good = false;
    if (token->type == T_NUMBER) {
        good = number_of(token->text, out);
    } else if (token->type == T_WORD) {
        for (size_t i = r->known.len; i-- && !good;) {
            if (!str_eq(r->known.items[i].name, token->text)) continue;
            *out = r->known.items[i].value;
            good = true;
        }
    } else if (token->type == T_MARK && token->text.ptr[0] == '(') {
        good = expression(r, out) && is_mark(r, r->pos, ')');
        r->pos++;
    } else if (token->type == T_MARK && (token->text.ptr[0] == '-' || token->text.ptr[0] == '+')) {
        good = primary(r, out);
        if (good && token->text.ptr[0] == '-') out->v = -out->v;
    }
    r->depth--;
    return good;
}

static bool term(Reading *r, Value *out) {
    if (!primary(r, out)) return false;
    while (is_mark(r, r->pos, '*') || is_mark(r, r->pos, '/') || is_mark(r, r->pos, '%')) {
        char op = r->tokens.items[r->pos++].text.ptr[0];
        Value right;
        if (!primary(r, &right)) return false;
        bool whole = out->whole && right.whole;
        if (op == '*') {
            out->v *= right.v;
        } else {
            if ((whole && right.v == 0) || (op == '%' && !whole)) return false;
            if (op == '%')
                out->v = fmod(out->v, right.v);
            else
                out->v = whole ? trunc(out->v / right.v) : out->v / right.v;
        }
        out->whole = whole;
    }
    return true;
}

static bool expression(Reading *r, Value *out) {
    if (!term(r, out)) return false;
    while (is_mark(r, r->pos, '+') || is_mark(r, r->pos, '-')) {
        char op = r->tokens.items[r->pos++].text.ptr[0];
        Value right;
        if (!term(r, &right)) return false;
        out->v = op == '+' ? out->v + right.v : out->v - right.v;
        out->whole = out->whole && right.whole;
    }
    return true;
}

// The comment after the `;` or `,` that ends a declarator, on the same line.
static void add_note(Arena *a, Str source, size_t from, Json *size) {
    Str rest = str_from_pos(source, from), line = rest;
    ptrdiff_t end = str_find_char(rest, '\n');
    if (end >= 0) line = str_sub(rest, 0, (size_t)end);
    line = str_trim(line);
    if (!str_starts(line, S("//"))) return;
    size_t at = 0;
    while (at < line.len && (line.ptr[at] == '/' || line.ptr[at] == ' ')) at++;
    Str note = str_trim(str_from_pos(line, at));
    json_set(a, size, "note", json_from_str(str_chars(note, 0, MAX_NOTE_CHARS)));
}

// `[static] [const|constexpr] double|int|float NAME = expression [, ...];` starting at r->pos.
static void declaration(Reading *r, Str source, Json *sizes) {
    bool constant = false, is_int = false;
    int types = 0;
    while (is_mark(r, r->pos, '[') && is_mark(r, r->pos + 1, '[')) { // [[attributes]]
        while (r->pos + 1 < r->tokens.len && !(is_mark(r, r->pos, ']') && is_mark(r, r->pos + 1, ']'))) r->pos++;
        r->pos += 2;
    }
    for (; r->pos < r->tokens.len && r->tokens.items[r->pos].type == T_WORD; r->pos++) {
        Str word = r->tokens.items[r->pos].text;
        if (str_eq(word, S("const")) || str_eq(word, S("constexpr")))
            constant = true;
        else if (str_eq(word, S("double")) || str_eq(word, S("float")))
            types++;
        else if (str_eq(word, S("int")))
            types++, is_int = true;
        else if (!str_eq(word, S("static")))
            break;
    }
    if (!constant || types != 1) return;
    while (r->pos + 1 < r->tokens.len && r->tokens.items[r->pos].type == T_WORD && is_mark(r, r->pos + 1, '=')) {
        Str name = r->tokens.items[r->pos].text;
        r->pos += 2;
        r->depth = 0;
        Value value;
        bool good = expression(r, &value) && (is_mark(r, r->pos, ';') || is_mark(r, r->pos, ','));
        if (!good) { // on to the next declarator, never past a brace: the caller counts those
            int round = 0;
            while (r->pos < r->tokens.len && !is_mark(r, r->pos, '{') && !is_mark(r, r->pos, '}') &&
                   !is_mark(r, r->pos, ';') && !(round <= 0 && is_mark(r, r->pos, ','))) {
                round += is_mark(r, r->pos, '(') - is_mark(r, r->pos, ')');
                r->pos++;
            }
        } else if (isfinite(value.v)) {
            bool whole = is_int || value.whole;
            double v = is_int ? trunc(value.v) : value.v;
            list_push(r->arena, &r->known, (Symbol){name, {v, is_int}});
            if (name.ptr[0] != '_' && sizes->arr.len < MAX_SIZES) {
                Json size = json_obj();
                json_set(r->arena, &size, "name", json_from_str(str_dup(r->arena, name)));
                json_set(r->arena, &size, "value",
                         whole && fabs(v) < 0x1p53 ? json_from_i64((int64_t)v) : json_from_f64(v + 0.0));
                add_note(r->arena, source, r->tokens.items[r->pos].end, &size);
                json_push(r->arena, sizes, size);
            }
        }
        if (!is_mark(r, r->pos, ',')) return;
        r->pos++;
    }
}

Json named_sizes(Arena *a, Str source_text) {
    Json sizes = json_arr();
    Reading r = {.arena = a, .tokens = tokens_of(a, source_text)};
    int braces = 0;
    bool start = true;
    while (r.pos < r.tokens.len) {
        if (is_mark(&r, r.pos, '{')) {
            braces++, r.pos++;
        } else if (is_mark(&r, r.pos, '}')) {
            braces -= braces > 0;
            start = braces == 0;
            r.pos++;
        } else if (braces == 0 && is_mark(&r, r.pos, ';')) {
            start = true, r.pos++;
        } else if (braces == 0 && start) {
            size_t before = r.pos;
            declaration(&r, source_text, &sizes);
            if (r.pos == before) r.pos++;
            start = is_mark(&r, r.pos, ';') || is_mark(&r, r.pos, '{') || is_mark(&r, r.pos, '}');
        } else {
            r.pos++;
        }
    }
    return sizes;
}

// ---- one part's mesh ------------------------------------------------------------------------------------------------

typedef struct Drawn {
    OccMesh mesh;
    LIST(uint32_t) starts; // of each face with triangles, the first of them
    StrList names;
    LIST(V) segments; // two points each
} Drawn;

static Str coordinate(Arena *a, char axis, double at, double toward) {
    return str_fmt(a, "flat %c=%.*s facing %c%c", axis, STR_ARG(num_text(a, at, 2)), toward > 0 ? '+' : '-',
                   axis - 'a' + 'A');
}

// What a click on the face is told: "flat z=6 facing +Z", "round 3.4 mm along Z x=5 y=0".
static Str face_name(Arena *a, Occ face) {
    static const char *const types[] = {"plane",   "cylinder",   "cone",      "sphere", "torus", "bezier",
                                        "bspline", "revolution", "extrusion", "offset", "other"};
    OccFace info;
    if (!occ_face_info(face, &info)) return S("");
    if (info.type == OCC_PLANE) {
        OccPoint point;
        if (!occ_face_at(face, info.u0, info.v0, &point)) return S("");
        V n = point.normal;
        if (fabs(n.x) > 0.99999) return coordinate(a, 'x', point.at.x, n.x);
        if (fabs(n.y) > 0.99999) return coordinate(a, 'y', point.at.y, n.y);
        if (fabs(n.z) > 0.99999) return coordinate(a, 'z', point.at.z, n.z);
        return str_fmt(a, "flat facing %.*s", STR_ARG(at_text(a, n)));
    }
    if (info.type == OCC_CYLINDER) {
        Str name = axis_name(a, info.axis);
        Buf out = {};
        buf_fmt(&out, "round %.*s mm along %.*s", STR_ARG(num_text(a, 2 * info.r, 3)), STR_ARG(name));
        const double origin[3] = {info.origin.x, info.origin.y, info.origin.z};
        for (int i = 0; name.len == 1 && i < 3; i++) {
            if ("XYZ"[i] != name.ptr[0]) buf_fmt(&out, " %c=%.*s", "xyz"[i], STR_ARG(num_text(a, origin[i], 2)));
        }
        return buf_take(&out, a);
    }
    V middle = {};
    if (!occ_inspect_centre(face, &middle)) middle = occ_centre(face);
    return str_fmt(a, "%s surface near %.*s", types[info.type], STR_ARG(at_text(a, middle)));
}

// The outline of every face as line segments, each edge once and without the seams of round faces.
static void outline(Arena *a, const Occ *faces, int face_count, double step, Drawn *out) {
    Index *seen = index_new(a, (size_t)face_count * 4);
    LIST(Occ) edges_seen = {};
    for (int f = 0; f < face_count; f++) {
        Occ *edges;
        int count = occ_subs(faces[f], OCC_EDGE, &edges);
        for (int e = 0; e < count; e++) {
            uint64_t *key = NEW(a, uint64_t);
            *key = occ_key(edges[e]);
            Str bytes = {(const char *)key, sizeof *key};
            size_t at;
            if (index_get(seen, bytes, &at) && edges_seen.items && occ_same(edges_seen.items[at], edges[e])) continue;
            index_put(seen, bytes, edges_seen.len);
            list_push(a, &edges_seen, edges[e]);
            V *points;
            int n = occ_edge_points(edges[e], faces[f], step, &points);
            for (int i = 0; i + 1 < n; i++) {
                list_push(a, &out->segments, points[i]);
                list_push(a, &out->segments, points[i + 1]);
            }
        }
    }
}

// A part's mesh for the card: vertices and triangles face by face, so a clicked triangle names its face.
static bool draw(Arena *a, Occ shape, double tolerance, Drawn *out, Err *err) {
    *out = (Drawn){};
    Occ *faces;
    int face_count = occ_subs(shape, OCC_FACE, &faces);
    if (face_count < 0) return fail(a, err, 0, "%s", occ_error());
    occ_clean(shape); // the STL's mesh is far finer than a screen needs
    if (!occ_mesh(shape, tolerance, false, 0.25, &out->mesh)) return fail(a, err, 0, "%s", occ_error());
    if (!out->mesh.triangle_count) return fail(a, err, 0, "the part has no surface to draw");
    for (size_t t = 0; t < out->mesh.triangle_count; t++) {
        uint32_t face = out->mesh.face[t];
        if (t && face == out->mesh.face[t - 1]) continue;
        list_push(a, &out->starts, (uint32_t)t);
        list_push(a, &out->names,
                  face_count <= MAX_NAMED_FACES && face < (uint32_t)face_count ? face_name(a, faces[face]) : S(""));
    }
    if (face_count <= MAX_OUTLINED_FACES) outline(a, faces, face_count, MAX(0.2, 12 * tolerance), out);
    return true;
}

// ---- the file -------------------------------------------------------------------------------------------------------

// To 3 digits as numpy's round does, which is not quite Python's.
static void write_points(JsonWriter *w, const V *points, size_t count) {
    jw_arr(w);
    for (size_t i = 0; i < count; i++) {
        jw_f64(w, nearbyint(points[i].x * 1000) / 1000);
        jw_f64(w, nearbyint(points[i].y * 1000) / 1000);
        jw_f64(w, nearbyint(points[i].z * 1000) / 1000);
    }
    jw_arr_end(w);
}

static void write_value(JsonWriter *w, const char *key, const Json *value) {
    jw_key(w, str_from(key));
    if (value)
        jw_json(w, value);
    else
        jw_null(w);
}

static bool write_kind(Arena *a, JsonWriter *w, const Assembly *of, const CadKind *kind, bool bought, Err *err) {
    Bounds box;
    if (!occ_bounds(kind->shape, &box)) return fail(a, err, 0, "%s", occ_error());
    double tolerance = MAX(0.02, v_length(box.size) / 1500);
    Drawn drawn;
    if (!draw(a, kind->shape, tolerance, &drawn, err)) return false;
    if (drawn.mesh.triangle_count > MAX_TRIANGLES / of->kinds.len && !draw(a, kind->shape, 5 * tolerance, &drawn, err))
        return false;
    jw_obj(w);
    jw_key(w, S("name")), jw_str(w, kind->name);
    jw_key(w, S("count")), jw_i64(w, kind->count);
    jw_key(w, S("colour")), jw_str(w, kind->color);
    Json size = point_json(a, box.size, 2);
    write_value(w, "size", &size);
    jw_key(w, S("bought")), jw_bool(w, bought);
    jw_key(w, S("positions"));
    write_points(w, drawn.mesh.points, drawn.mesh.point_count);
    jw_key(w, S("triangles"));
    jw_arr(w);
    for (size_t t = 0; t < drawn.mesh.triangle_count; t++) {
        for (int i = 0; i < 3; i++) jw_u64(w, drawn.mesh.corners[t][i]);
    }
    jw_arr_end(w);
    jw_key(w, S("faces"));
    jw_arr(w);
    list_for(uint32_t, start, &drawn.starts) jw_u64(w, *start);
    jw_arr_end(w);
    jw_key(w, S("face_names"));
    jw_arr(w);
    list_for(Str, name, &drawn.names) jw_str(w, *name);
    jw_arr_end(w);
    jw_key(w, S("edges"));
    write_points(w, drawn.segments.items, drawn.segments.len);
    jw_obj_end(w);
    return true;
}

static bool is_bought(const CheckedPlans *plans, Str name) {
    for (size_t i = 0; i < json_len(&plans->buy); i++) {
        if (str_eq(json_str(json_get(json_at(&plans->buy, i), "name")), name)) return true;
    }
    return false;
}

bool design_write(Arena *a, const Assembly *of, const CheckedPlans *plans, Json sizes, const Json *report, Str path,
                  Err *err) {
    Buf out = {};
    JsonWriter w = jw_text(&out);
    jw_obj(&w);
    jw_key(&w, S("format")), jw_str(&w, S("physical-design"));
    jw_key(&w, S("version")), jw_i64(&w, 1);
    write_value(&w, "name", json_get(report, "name"));
    write_value(&w, "size", json_path(report, "bbox.size"));
    jw_key(&w, S("kinds"));
    jw_arr(&w);
    list_for(CadKind, kind, &of->kinds) {
        if (write_kind(a, &w, of, kind, of->several && is_bought(plans, kind->name), err)) continue;
        buf_free(&out);
        return false;
    }
    jw_arr_end(&w);
    jw_key(&w, S("instances"));
    jw_arr(&w);
    list_for(CadInstance, one, &of->instances) {
        jw_obj(&w);
        jw_key(&w, S("kind")), jw_i64(&w, one->kind);
        jw_key(&w, S("place"));
        jw_arr(&w);
        double pose[7];
        pose_of(one->place, pose);
        for (int i = 0; i < 7; i++) jw_f64(&w, pose[i]);
        jw_arr_end(&w);
        jw_obj_end(&w);
    }
    jw_arr_end(&w);
    write_value(&w, "sizes", &sizes);
    // The card shows the clashes with the other warnings.
    jw_key(&w, S("warnings"));
    jw_arr(&w);
    const Json *warnings = json_get(report, "warnings"), *clashes = json_get(report, "clashes");
    for (size_t i = 0; i < json_len(warnings); i++) jw_json(&w, json_at(warnings, i));
    for (size_t i = 0; i < json_len(clashes); i++) {
        bool there = false;
        for (size_t k = 0; !there && k < json_len(warnings); k++)
            there = json_eq(json_at(warnings, k), json_at(clashes, i));
        if (!there) jw_json(&w, json_at(clashes, i));
    }
    jw_arr_end(&w);
    write_value(&w, "moves", &plans->moves);
    write_value(&w, "steps", &plans->steps);
    write_value(&w, "buy", &plans->buy);
    write_value(&w, "tools", &plans->tools);
    jw_obj_end(&w);
    bool written = file_write(a, path, buf_view(&out), 0644, err);
    buf_free(&out);
    return written;
}
