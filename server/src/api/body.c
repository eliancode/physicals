// Request bodies and queries, refused with the words the Rust server's framework used.
#include "api/internal.h"

// ---- the content type -----------------------------------------------------------------------------------------------
static bool is_mime_token(Str s) {
    for (size_t i = 0; i < s.len; i++) {
        char c = s.ptr[i];
        bool letter_or_digit = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
        if (!letter_or_digit && (c == '\0' || !strchr("!#$%&'*+-.^_`|~", c))) return false;
    }
    return s.len > 0;
}

// application/json, or application/<anything>+json, with parameters that are well formed.
static bool is_json_type(Str value) {
    if (!str_is_some(value)) return false;
    Str essence, params, type, subtype;
    if (!str_cut(value, S(";"), &essence, &params)) params = STR_NONE;
    if (!str_cut(str_trim_ascii(essence), S("/"), &type, &subtype) || !str_eq_nocase(type, S("application")) ||
        !is_mime_token(subtype))
        return false;
    Str part;
    while (str_is_some(params) && str_next_split(&params, ';', &part)) {
        Str name, content;
        part = str_trim_ascii(part);
        if (!part.len) continue;
        if (!str_cut(part, S("="), &name, &content) || !is_mime_token(name) || !content.len) return false;
    }
    return str_eq_nocase(subtype, S("json")) ||
           (subtype.len > 5 && str_eq_nocase(str_from_pos(subtype, subtype.len - 5), S("+json")));
}

// ---- where in the document it went wrong ----------------------------------------------------------------------------
// The reader of the types does not say which field it was in, so after a failure the text is walked once more the same
// way, keeping the path ("order[0]"), up to the first thing that is wrong.
static bool walk(Arena *a, JsonParser *p, const Type *t, Buf *path);

static bool walk_member(Arena *a, JsonParser *p, const Type *t, Buf *path, Str key) {
    size_t mark = path->len;
    if (mark) buf_char(path, '.');
    buf_str(path, key);
    if (!jp_colon(p)) return false;
    if (t ? !walk(a, p, t, path) : !jp_ignore(p)) return false;
    path->len = mark;
    return true;
}

static bool walk_element(Arena *a, JsonParser *p, const Type *t, Buf *path, size_t index) {
    size_t mark = path->len;
    buf_fmt(path, "[%zu]", index);
    if (!walk(a, p, t, path)) return false;
    path->len = mark;
    return true;
}

static bool may_be_absent(const Field *f) {
    Kind k = f->type->kind;
    return (f->flags & F_DEFAULT) || k == K_OPT || k == K_OPT_STR || k == K_PTR || k == K_JSON;
}

static bool walk_object(Arena *a, JsonParser *p, const Type *t, Buf *path) {
    size_t count = 0;
    while (t->fields[count].name) count++;
    bool *seen = NEW_N(a, bool, count);
    if (!jp_enter(p)) return false;
    for (bool first = true, more;;) {
        Str key;
        if (!jp_map_next(p, &first, &more)) return false;
        if (!more) break;
        if (!jp_string(p, &key)) return false;
        size_t i = 0;
        while (i < count && !str_eq(str_from(t->fields[i].name), key)) i++;
        if (i < count && seen[i]) return false;
        if (i < count) seen[i] = true;
        if (!walk_member(a, p, i < count ? t->fields[i].type : nullptr, path, key)) return false;
    }
    for (size_t i = 0; i < count; i++)
        if (!seen[i] && !may_be_absent(&t->fields[i])) return false;
    return jp_end_map(p);
}

// An array: a list, or a struct written as the values of its fields in order.
static bool walk_array(Arena *a, JsonParser *p, const Type *t, Buf *path) {
    if (!jp_enter(p)) return false;
    bool first = true, more = true;
    const Field *f = t->kind == K_STRUCT ? t->fields : nullptr;
    for (size_t i = 0; !f || f->name; i++) {
        if (!jp_seq_next(p, &first, &more)) return false;
        if (!more) break;
        if (!walk_element(a, p, f ? f->type : t->item, path, i)) return false;
        if (f) f++;
    }
    for (; f && f->name; f++)
        if (!(f->flags & F_DEFAULT)) return false;
    return jp_end_seq(p);
}

static bool walk(Arena *a, JsonParser *p, const Type *t, Buf *path) {
    int c = jp_peek(p);
    if (t->kind == K_STRUCT) return c == '{' ? walk_object(a, p, t, path) : c == '[' && walk_array(a, p, t, path);
    if (t->kind == K_LIST) return c == '[' && walk_array(a, p, t, path);
    Json v;
    Err err = {};
    void *value = arena_alloc(a, t->size);
    return jp_value(p, &v) && type_read(a, t, &v, value, &err);
}

static Str error_path(Arena *a, const Type *t, Str text) {
    JsonParser p;
    Buf path = {};
    jp_init(&p, a, text);
    bool ok = walk(a, &p, t, &path);
    jp_free(&p);
    if (ok) path.len = 0;
    return buf_take(&path, a);
}

// serde_json's "data" errors; everything else is about the text not being JSON.
static bool is_data_error(Str message) {
    static const char *const starts[] = {"invalid type",  "invalid value",   "invalid length", "missing field",
                                         "unknown field", "unknown variant", "duplicate field"};
    for (size_t i = 0; i < COUNT_OF(starts); i++)
        if (str_starts(message, str_from(starts[i]))) return true;
    return false;
}

// ---- bodies ---------------------------------------------------------------------------------------------------------
bool api_json_body(HttpReq *req, HttpRes *res, const Type *type, void *out) {
    if (!is_json_type(header_get(&req->headers, "content-type"))) {
        api_fail(res, 415, "unsupported_media_type", "send the body as application/json");
        return false;
    }
    if (req->body_too_big) {
        api_fail(res, 413, "bad_body", "the request body could not be read");
        return false;
    }
    Err err = {};
    if (type_parse(req->a, type, req->body, out, &err)) return true;
    bool data = is_data_error(err.msg);
    Str path = error_path(req->a, type, req->body);
    api_fail(res, data ? 422 : 400, data ? "invalid_body" : "malformed_json", "Failed to %s: %.*s%s%.*s",
             data ? "deserialize the JSON body into the target type" : "parse the request body as JSON", STR_ARG(path),
             path.len ? ": " : "", STR_ARG(err.msg));
    return false;
}

bool api_optional_json_body(HttpReq *req, HttpRes *res, const Type *type, void *out) {
    if (req->body_too_big) {
        api_fail(res, 400, "bad_body", "the request body could not be read");
        return false;
    }
    size_t i = 0;
    while (i < req->body.len && req->body.ptr[i] != '\0' && strchr(" \t\n\f\r", req->body.ptr[i])) i++;
    if (i == req->body.len) return true;
    Err err = {};
    if (type_parse(req->a, type, req->body, out, &err)) return true;
    bool data = is_data_error(err.msg);
    api_fail_str(res, data ? 422 : 400, data ? "invalid_body" : "malformed_json", err.msg);
    return false;
}

// ---- queries --------------------------------------------------------------------------------------------------------
static int hex_value(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

// As an HTML form is read: `+` is a space, and what is not an escape stays.
static Str form_decode(Arena *a, Str s) {
    char *out = arena_alloc(a, s.len + 1);
    size_t n = 0;
    for (size_t i = 0; i < s.len; i++) {
        char c = s.ptr[i];
        int hi = c == '%' && i + 2 < s.len ? hex_value(s.ptr[i + 1]) : -1;
        int lo = hi >= 0 ? hex_value(s.ptr[i + 2]) : -1;
        if (lo >= 0) {
            c = (char)(hi * 16 + lo);
            i += 2;
        } else if (c == '+') {
            c = ' ';
        }
        out[n++] = c;
    }
    return utf8_lossy(a, (Str){out, n});
}

// Rust's message for a text that is not an i64, or null. It reads left to right, so the first fault wins.
static const char *parse_i64(Str s, int64_t *out) {
    if (!s.len) return "cannot parse integer from empty string";
    bool negative = s.ptr[0] == '-';
    size_t i = negative || s.ptr[0] == '+' ? 1 : 0;
    if (i == s.len) return "invalid digit found in string";
    int64_t v = 0;
    for (; i < s.len; i++) {
        if (s.ptr[i] < '0' || s.ptr[i] > '9') return "invalid digit found in string";
        int digit = s.ptr[i] - '0';
        if (__builtin_mul_overflow(v, 10, &v) || __builtin_add_overflow(v, negative ? -digit : digit, &v))
            return negative ? "number too small to fit in target type" : "number too large to fit in target type";
    }
    *out = v;
    return nullptr;
}

static const char *parse_bool(Str s, bool *out) {
    if (!str_eq(s, S("true")) && !str_eq(s, S("false"))) return "provided string was not `true` or `false`";
    *out = str_eq(s, S("true"));
    return nullptr;
}

// Reads one known field; others are ignored.
static bool query_field(HttpReq *req, HttpRes *res, const char *name, int64_t *number, bool *flag) {
    Str rest = req->query, part;
    bool seen = false;
    while (str_is_some(rest) && str_next_split(&rest, '&', &part)) {
        if (!part.len) continue;
        Str key, value;
        if (!str_cut(part, S("="), &key, &value)) value = S("");
        if (!str_eq(form_decode(req->a, key), str_from(name))) continue;
        if (seen) {
            api_fail(res, 422, "invalid_query", "Failed to deserialize query string: duplicate field `%s`", name);
            return false;
        }
        seen = true;
        Str text = form_decode(req->a, value);
        const char *problem = number ? parse_i64(text, number) : parse_bool(text, flag);
        if (problem) {
            api_fail(res, 422, "invalid_query", "Failed to deserialize query string: %s: %s", name, problem);
            return false;
        }
    }
    return true;
}

bool api_query_i64(HttpReq *req, HttpRes *res, const char *name, int64_t *out) {
    return query_field(req, res, name, out, nullptr);
}

bool api_query_bool(HttpReq *req, HttpRes *res, const char *name, bool *out) {
    return query_field(req, res, name, nullptr, out);
}
