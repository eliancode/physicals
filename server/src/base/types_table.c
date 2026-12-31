// What serde's derive did, driven by one table per type: writing, reading, copying, comparing.
//
// Reading follows serde_json step by step. From text it reads as it goes, so the first thing wrong in the document is
// the one reported, at serde_json's line and column. A value that serde buffered (the body of a tagged union, the
// extra keys next to a flattened field) is parsed into a tree first and then read from there, without a position.
#include "base/json.h"

#include <math.h>
#include <stdio.h>

const Type T_BOOL = {.kind = K_BOOL, .name = "bool", .size = sizeof(bool)};
const Type T_I32 = {.kind = K_I32, .name = "i32", .size = sizeof(int32_t)};
const Type T_U32 = {.kind = K_U32, .name = "u32", .size = sizeof(uint32_t)};
const Type T_I64 = {.kind = K_I64, .name = "i64", .size = sizeof(int64_t)};
const Type T_U64 = {.kind = K_U64, .name = "u64", .size = sizeof(uint64_t)};
const Type T_USIZE = {.kind = K_USIZE, .name = "usize", .size = sizeof(size_t)};
const Type T_F32 = {.kind = K_F32, .name = "f32", .size = sizeof(float)};
const Type T_F64 = {.kind = K_F64, .name = "f64", .size = sizeof(double)};
const Type T_STR = {.kind = K_STR, .name = "String", .size = sizeof(Str)};
const Type T_OPT_STR = {.kind = K_OPT_STR, .name = "String", .size = sizeof(Str)};
const Type T_STRMAP = {.kind = K_STRMAP, .name = "BTreeMap", .size = sizeof(StrMap)};
const Type T_JSON = {.kind = K_JSON, .name = "Value", .size = sizeof(Json)};
const Type T_OPT_BOOL = {.kind = K_OPT, .size = sizeof(OptBool), .item = &T_BOOL};
const Type T_OPT_I32 = {.kind = K_OPT, .size = sizeof(OptI32), .item = &T_I32};
const Type T_OPT_U32 = {.kind = K_OPT, .size = sizeof(OptU32), .item = &T_U32};
const Type T_OPT_I64 = {.kind = K_OPT, .size = sizeof(OptI64), .item = &T_I64};
const Type T_OPT_U64 = {.kind = K_OPT, .size = sizeof(OptU64), .item = &T_U64};
const Type T_OPT_F32 = {.kind = K_OPT, .size = sizeof(OptF32), .item = &T_F32};
const Type T_OPT_F64 = {.kind = K_OPT, .size = sizeof(OptF64), .item = &T_F64};
const Type T_STR_LIST = TYPE_LIST(T_STR);

// Any LIST(T) seen as bytes.
typedef struct AnyList {
    char *items;
    size_t len, cap;
} AnyList;

// An Opt struct is { bool has; T v; }, so the value is its last `item->size` bytes.
static size_t opt_offset(const Type *t) { return t->size - t->item->size; }
static size_t stride(const Type *t) {
    return t->kind == K_FIXED && !t->item->size ? t->size / t->count : t->item->size;
}
static int tag_of(const void *value) { return *(const int *)value; }

static const Variant *variant_of(const Type *t, int tag) {
    for (const Variant *v = t->variants; v->name; v++)
        if (v->value == tag) return v;
    return nullptr;
}

const char *enum_name(const Type *t, int value) {
    for (const EnumName *n = t->names; n->name; n++)
        if (n->value == value && !n->alias) return n->name;
    return nullptr;
}

bool enum_value(const Type *t, Str name, int *out) {
    for (const EnumName *n = t->names; n->name; n++) {
        if (str_eq(str_from(n->name), name)) {
            *out = n->value;
            return true;
        }
    }
    return false;
}

// ---- writing --------------------------------------------------------------------------------------------------------
// "Absent" for F_SKIP_NONE: null, false, zero or empty.
static bool is_none(const Type *t, const void *value) {
    switch (t->kind) {
    case K_BOOL: return !*(const bool *)value;
    case K_I32:
    case K_U32:
    case K_ENUM: return *(const int32_t *)value == 0;
    case K_I64:
    case K_U64: return *(const int64_t *)value == 0;
    case K_USIZE: return *(const size_t *)value == 0;
    case K_F32: return *(const float *)value == 0;
    case K_F64: return *(const double *)value == 0;
    case K_STR: return ((const Str *)value)->len == 0;
    case K_OPT_STR: return !str_is_some(*(const Str *)value);
    case K_OPT: return !*(const bool *)value;
    case K_PTR: return !*(void *const *)value;
    case K_LIST: return ((const AnyList *)value)->len == 0;
    case K_STRMAP: return ((const StrMap *)value)->len == 0;
    case K_JSON: return ((const Json *)value)->type == J_NULL;
    case K_FIXED:
        for (size_t i = 0; i < t->count; i++)
            if (!is_none(t->item, (const char *)value + i * stride(t))) return false;
        return true;
    case K_STRUCT:
        for (const Field *f = t->fields; f->name; f++)
            if (!is_none(f->type, (const char *)value + f->offset)) return false;
        return true;
    case K_UNION: return false;
    }
    return false;
}

static void write_members(JsonWriter *w, const Type *t, const void *value);

static void write_fields(JsonWriter *w, const Type *t, const void *value) {
    for (const Field *f = t->fields; f->name; f++) {
        const void *at = (const char *)value + f->offset;
        if ((f->flags & F_SKIP_NONE) && is_none(f->type, at)) continue;
        if (f->flags & F_FLATTEN) {
            if (f->type->kind == K_PTR) {
                if (*(void *const *)at) write_members(w, f->type->item, *(void *const *)at);
            } else if (f->type->kind == K_OPT) {
                if (*(const bool *)at) write_members(w, f->type->item, (const char *)at + opt_offset(f->type));
            } else {
                write_members(w, f->type, at);
            }
            continue;
        }
        jw_key(w, str_from(f->name));
        type_write(w, f->type, at);
    }
}

// The keys of a struct or union, without the braces.
static void write_members(JsonWriter *w, const Type *t, const void *value) {
    if (t->kind == K_STRUCT) {
        write_fields(w, t, value);
        return;
    }
    const Variant *v = variant_of(t, tag_of(value));
    if (!v) die("%s has no variant %d", t->name, tag_of(value));
    const void *body = (const char *)value + t->union_offset;
    jw_key(w, str_from(t->tag));
    jw_str(w, str_from(v->name));
    if (!v->body) return;
    if (t->content) {
        jw_key(w, str_from(t->content));
        type_write(w, v->body, body);
    } else {
        write_members(w, v->body, body);
    }
}

void type_write(JsonWriter *w, const Type *t, const void *value) {
    switch (t->kind) {
    case K_BOOL: jw_bool(w, *(const bool *)value); break;
    case K_I32: jw_i64(w, *(const int32_t *)value); break;
    case K_U32: jw_u64(w, *(const uint32_t *)value); break;
    case K_I64: jw_i64(w, *(const int64_t *)value); break;
    case K_U64: jw_u64(w, *(const uint64_t *)value); break;
    case K_USIZE: jw_u64(w, *(const size_t *)value); break;
    case K_F32: jw_f32(w, *(const float *)value); break;
    case K_F64: jw_f64(w, *(const double *)value); break;
    case K_STR: jw_str(w, str_is_some(*(const Str *)value) ? *(const Str *)value : S("")); break;
    case K_OPT_STR: jw_str(w, *(const Str *)value); break;
    case K_OPT:
        if (*(const bool *)value)
            type_write(w, t->item, (const char *)value + opt_offset(t));
        else
            jw_null(w);
        break;
    case K_PTR:
        if (*(void *const *)value)
            type_write(w, t->item, *(void *const *)value);
        else
            jw_null(w);
        break;
    case K_ENUM: jw_str(w, str_from(enum_name(t, *(const int *)value))); break;
    case K_STRUCT:
    case K_UNION:
        jw_obj(w);
        write_members(w, t, value);
        jw_obj_end(w);
        break;
    case K_LIST:
    case K_FIXED: {
        const AnyList *list = value;
        const char *items = t->kind == K_LIST ? list->items : value;
        size_t n = t->kind == K_LIST ? list->len : t->count;
        jw_arr(w);
        for (size_t i = 0; i < n; i++) type_write(w, t->item, items + i * stride(t));
        jw_arr_end(w);
        break;
    }
    case K_STRMAP: {
        const StrMap *m = value;
        jw_obj(w);
        for (size_t i = 0; i < m->len; i++) {
            jw_key(w, m->items[i].key);
            jw_str(w, m->items[i].value);
        }
        jw_obj_end(w);
        break;
    }
    case K_JSON: jw_json(w, value); break;
    }
}

Json type_to_json(Arena *a, const Type *t, const void *value) {
    JsonWriter w = jw_tree(a);
    type_write(&w, t, value);
    return w.root;
}

Str type_to_text(Arena *a, const Type *t, const void *value) {
    Buf b = {};
    JsonWriter w = jw_text(&b);
    type_write(&w, t, value);
    return buf_take(&b, a);
}

// ---- reading --------------------------------------------------------------------------------------------------------
typedef struct Dec {
    Arena *a;
    JsonParser p; // only used when reading from text
    Str msg;      // what went wrong
    size_t at;    // where, when `positioned`
    bool positioned;
    bool content; // reading what serde had buffered, which words and accepts a few things differently
} Dec;

// The value being read is `node`, or, when node is null, the text at the parser's position.
static bool read_value(Dec *d, const Type *t, const Json *node, void *out);

[[gnu::format(printf, 2, 3)]] static bool derr(Dec *d, const char *fmt, ...) {
    va_list args;
    va_start(args, fmt);
    d->msg = str_vfmt(d->a, fmt, args);
    va_end(args);
    d->positioned = false;
    return false;
}

// Takes over the error of a failed jp_ call, which has its position.
static bool from_parser(Dec *d) {
    d->msg = str_from(d->p.error);
    d->at = d->p.error_at;
    d->positioned = true;
    return false;
}

// serde_json gives an error without a position the place where the reader is when the enclosing value ends.
static void fix(Dec *d, const Json *node) {
    if (node || d->positioned) return;
    d->at = d->p.pos;
    d->positioned = true;
}

// Controls, separators, format characters, private use and the common combining marks. Rust's own table also escapes
// unassigned code points and the combining marks of rarer scripts; only a message quoting one of those differs.
static bool unprintable(uint32_t c) {
    static const uint32_t ranges[][2] = {
        {0x00, 0x1f},       {0x7f, 0xa0},       {0xad, 0xad},       {0x300, 0x36f},     {0x483, 0x489},
        {0x591, 0x5bd},     {0x600, 0x605},     {0x610, 0x61a},     {0x61c, 0x61c},     {0x64b, 0x65f},
        {0x6dd, 0x6dd},     {0x70f, 0x70f},     {0x890, 0x891},     {0x8e2, 0x8e2},     {0x1680, 0x1680},
        {0x180b, 0x180f},   {0x1ab0, 0x1aff},   {0x1dc0, 0x1dff},   {0x2000, 0x200f},   {0x2028, 0x202f},
        {0x205f, 0x206f},   {0x20d0, 0x20f0},   {0x3000, 0x3000},   {0x3099, 0x309a},   {0xd800, 0xf8ff},
        {0xfe00, 0xfe0f},   {0xfe20, 0xfe2f},   {0xfeff, 0xfeff},   {0xfff0, 0xfffb},   {0xfffe, 0xffff},
        {0x110bd, 0x110bd}, {0x13430, 0x1343f}, {0x1bca0, 0x1bca3}, {0x1d173, 0x1d17a}, {0xe0000, 0x10ffff}};
    for (size_t i = 0; i < COUNT_OF(ranges); i++)
        if (c >= ranges[i][0] && c <= ranges[i][1]) return true;
    return false;
}

// A string as Rust's {:?} prints it.
static Str rust_debug(Arena *a, Str s) {
    Buf b = {};
    buf_char(&b, '"');
    for (size_t pos = 0; pos < s.len;) {
        size_t from = pos;
        uint32_t c = utf8_next(s, &pos);
        if (c == '"')
            buf_str(&b, S("\\\""));
        else if (c == '\\')
            buf_str(&b, S("\\\\"));
        else if (c == '\t')
            buf_str(&b, S("\\t"));
        else if (c == '\r')
            buf_str(&b, S("\\r"));
        else if (c == '\n')
            buf_str(&b, S("\\n"));
        else if (c == 0)
            buf_str(&b, S("\\0"));
        else if (unprintable(c))
            buf_fmt(&b, "\\u{%x}", (unsigned)c);
        else
            buf_add(&b, s.ptr + from, pos - from);
    }
    buf_char(&b, '"');
    return buf_take(&b, a);
}

// How serde names what it found.
static Str found(Dec *d, const Json *v) {
    switch (v->type) {
    case J_NULL: return S("null");
    case J_BOOL: return v->b ? S("boolean `true`") : S("boolean `false`");
    case J_INT: return str_fmt(d->a, "integer `%lld`", (long long)v->i);
    case J_UINT: return str_fmt(d->a, "integer `%llu`", (unsigned long long)v->u);
    case J_FLOAT: {
        Str digits = json_text(d->a, v);
        return str_fmt(d->a, "floating point `%.*s`", STR_ARG(digits));
    }
    case J_STR: {
        Str quoted = rust_debug(d->a, v->s);
        return str_fmt(d->a, "string %.*s", STR_ARG(quoted));
    }
    case J_ARR: return S("sequence");
    case J_OBJ: return S("map");
    }
    return S("");
}

static bool wrong_type(Dec *d, const Json *v, const char *expected) {
    Str what = found(d, v);
    return derr(d, "invalid type: %.*s, expected %s", STR_ARG(what), expected);
}

// The next value in the text is not of the type that is expected: say what it is.
static bool wrong_text(Dec *d, const char *expected) {
    Json v = json_null();
    int c = jp_peek(&d->p);
    bool ok = true;
    if (c == 'n')
        ok = jp_ident(&d->p, "null");
    else if (c == 't')
        ok = jp_ident(&d->p, "true"), v = json_from_bool(true);
    else if (c == 'f')
        ok = jp_ident(&d->p, "false"), v = json_from_bool(false);
    else if (c == '-' || (c >= '0' && c <= '9'))
        ok = jp_number(&d->p, &v);
    else if (c == '"')
        v.type = J_STR, ok = jp_string(&d->p, &v.s);
    else if (c == '[')
        v = json_arr();
    else if (c == '{')
        v = json_obj();
    else
        ok = jp_fail_here(&d->p, "expected value");
    if (!ok) return from_parser(d);
    wrong_type(d, &v, expected);
    fix(d, nullptr);
    return false;
}

static bool at_end(Dec *d) {
    jp_fail_here(&d->p, "EOF while parsing a value");
    return from_parser(d);
}

static bool read_bool(Dec *d, const Json *node, bool *out) {
    if (node) {
        if (node->type != J_BOOL) return wrong_type(d, node, "a boolean");
        *out = node->b;
        return true;
    }
    int c = jp_peek(&d->p);
    if (c < 0) return at_end(d);
    if (c != 't' && c != 'f') return wrong_text(d, "a boolean");
    *out = c == 't';
    return jp_ident(&d->p, *out ? "true" : "false") || from_parser(d);
}

static bool read_string(Dec *d, const Json *node, const char *expected, Str *out) {
    if (node) {
        if (node->type != J_STR) return wrong_type(d, node, expected);
        *out = node->s;
        return true;
    }
    int c = jp_peek(&d->p);
    if (c < 0) return at_end(d);
    if (c != '"') return wrong_text(d, expected);
    return jp_string(&d->p, out) || from_parser(d);
}

static bool convert_number(Dec *d, const Type *t, const Json *v, void *out) {
    if (v->type != J_INT && v->type != J_UINT && v->type != J_FLOAT) return wrong_type(d, v, t->name);
    if (t->kind == K_F32) {
        *(float *)out = v->type == J_INT ? (float)v->i : v->type == J_UINT ? (float)v->u : (float)v->f;
        return true;
    }
    if (t->kind == K_F64) return json_f64(v, out);
    if (v->type == J_FLOAT) return wrong_type(d, v, t->name);
    bool fits;
    uint64_t u = v->type == J_UINT ? v->u : (uint64_t)v->i;
    bool negative = v->type == J_INT && v->i < 0;
    switch (t->kind) {
    case K_I32: fits = negative ? v->i >= INT32_MIN : u <= INT32_MAX; break;
    case K_U32: fits = !negative && u <= UINT32_MAX; break;
    case K_I64: fits = v->type == J_INT; break;
    case K_U64: fits = !negative; break;
    default: fits = !negative && u <= SIZE_MAX; break;
    }
    if (!fits) {
        Str what = found(d, v);
        return derr(d, "invalid value: %.*s, expected %s", STR_ARG(what), t->name);
    }
    if (t->kind == K_I32)
        *(int32_t *)out = (int32_t)u;
    else if (t->kind == K_U32)
        *(uint32_t *)out = (uint32_t)u;
    else if (t->kind == K_USIZE)
        *(size_t *)out = (size_t)u;
    else
        *(uint64_t *)out = u;
    return true;
}

static bool read_number(Dec *d, const Type *t, const Json *node, void *out) {
    if (node) return convert_number(d, t, node, out);
    int c = jp_peek(&d->p);
    if (c < 0) return at_end(d);
    if (c != '-' && !(c >= '0' && c <= '9')) return wrong_text(d, t->name);
    Json v;
    if (!jp_number(&d->p, &v)) return from_parser(d);
    if (convert_number(d, t, &v, out)) return true;
    fix(d, nullptr);
    return false;
}

// An array with more elements than the visitor took.
static bool too_long(Dec *d, size_t len, size_t taken) {
    if (!d->content) return derr(d, "invalid length %zu, expected fewer elements in array", len);
    return derr(d, "invalid length %zu, expected %zu element%s in sequence", len, taken, taken == 1 ? "" : "s");
}

// ---- arrays and objects, from either source
typedef struct Walk {
    const Json *node; // null when walking the text
    size_t i;
    bool first;
} Walk;

static Walk walk(const Json *node) { return (Walk){node, 0, true}; }

// Whether there is another element or key.
static bool next_element(Dec *d, Walk *w, bool *more) {
    if (w->node) {
        *more = w->i < w->node->arr.len;
        return true;
    }
    return jp_seq_next(&d->p, &w->first, more) || from_parser(d);
}
// The element to read; null stands for the text.
static const Json *element(Walk *w) { return w->node ? &w->node->arr.items[w->i++] : nullptr; }

static bool next_key(Dec *d, Walk *w, Str *key, bool *more) {
    if (w->node) {
        *more = w->i < w->node->obj.len;
        if (*more) *key = w->node->obj.fields[w->i].key;
        return true;
    }
    if (!jp_map_next(&d->p, &w->first, more) || (*more && !jp_string(&d->p, key))) return from_parser(d);
    return true;
}
static bool key_value(Dec *d, Walk *w, const Json **node) {
    *node = w->node ? &w->node->obj.fields[w->i++].value : nullptr;
    return w->node || jp_colon(&d->p) || from_parser(d);
}

static bool enter(Dec *d) { return jp_enter(&d->p) || from_parser(d); }

// Ends an array or object read from text, after a visitor that returned `ok`. serde_json looks for the closing
// bracket either way, and only then places a visitor's error.
static bool leave(Dec *d, const Json *node, bool obj, bool ok) {
    if (node) return ok;
    bool closed = obj ? jp_end_map(&d->p) : jp_end_seq(&d->p);
    if (!ok) {
        fix(d, nullptr);
        return false;
    }
    return closed || from_parser(d);
}

static bool skip_value(Dec *d, const Json *node) { return node || jp_ignore(&d->p) || from_parser(d); }

// serde's Content: the value as it is, with repeated keys.
static bool buffer_value(Dec *d, const Json *node, Json *out) {
    if (node) {
        *out = *node;
        return true;
    }
    bool before = d->p.keep_dups;
    d->p.keep_dups = true;
    bool ok = jp_value(&d->p, out);
    d->p.keep_dups = before;
    return ok || from_parser(d);
}

static void keep(Dec *d, Json *obj, Str key, Json value) {
    if (obj->obj.len == obj->obj.cap)
        obj->obj.fields = list_grow_(d->a, obj->obj.fields, &obj->obj.cap, sizeof(JsonField));
    obj->obj.fields[obj->obj.len++] = (JsonField){key, value};
}

// ---- names
static void put_names(Buf *b, const char *const *names, size_t n) {
    if (n == 2) {
        buf_fmt(b, "`%s` or `%s`", names[0], names[1]);
        return;
    }
    if (n > 2) buf_str(b, S("one of "));
    for (size_t i = 0; i < n; i++) buf_fmt(b, "%s`%s`", i ? ", " : "", names[i]);
}

static bool unknown(Dec *d, const char *what, Str name, const char *const *names, size_t n) {
    Buf b = {};
    if (n) {
        buf_str(&b, S("expected "));
        put_names(&b, names, n);
    } else {
        buf_fmt(&b, "there are no %ss", what);
    }
    Str list = buf_take(&b, d->a);
    return derr(d, "unknown %s `%.*s`, %.*s", what, STR_ARG(name), STR_ARG(list));
}

static int by_text(const void *a, const void *b) { return strcmp(*(const char *const *)a, *(const char *const *)b); }

// The names an enum accepts, in serde's order: variant by variant, the names of one variant sorted.
static bool unknown_name(Dec *d, const Type *t, Str name) {
    size_t n = 0, filled = 0;
    while (t->names[n].name) n++;
    const char **names = NEW_N(d->a, const char *, n);
    for (size_t i = 0; i < n; i++) {
        size_t j = 0;
        while (t->names[j].value != t->names[i].value) j++;
        if (j < i) continue;
        size_t start = filled;
        for (; j < n; j++)
            if (t->names[j].value == t->names[i].value) names[filled++] = t->names[j].name;
        qsort(names + start, filled - start, sizeof(*names), by_text);
    }
    return unknown(d, "variant", name, names, n);
}

static bool unknown_variant(Dec *d, const Type *t, Str name) {
    size_t n = 0;
    while (t->variants[n].name) n++;
    const char **names = NEW_N(d->a, const char *, n);
    for (size_t i = 0; i < n; i++) names[i] = t->variants[i].name;
    return unknown(d, "variant", name, names, n);
}

static bool find_variant(Dec *d, const Type *t, Str name, const Variant **out) {
    for (*out = t->variants; (*out)->name; ++*out)
        if (str_eq(str_from((*out)->name), name)) return true;
    return unknown_variant(d, t, name);
}

// The name of a tag read as an identifier. From a buffer, serde also takes the variant's index.
static bool read_tag(Dec *d, const Type *t, const Json *node, const Variant **out) {
    Str name;
    if (node && d->content && ((node->type == J_INT && node->i >= 0) || node->type == J_UINT)) {
        uint64_t index = node->type == J_UINT ? node->u : (uint64_t)node->i;
        size_t n = 0;
        while (t->variants[n].name) n++;
        if (index >= n)
            return derr(d, "invalid value: integer `%llu`, expected variant index 0 <= i < %zu",
                        (unsigned long long)index, n);
        *out = &t->variants[index];
        return true;
    }
    if (!read_string(d, node, "variant identifier", &name)) return false;
    if (find_variant(d, t, name, out)) return true;
    fix(d, node);
    return false;
}

// ---- unit variants: enums, and the tag of an adjacently tagged union
static bool read_unit(Dec *d, const Json *node, const char *expected) {
    if (node) return node->type == J_NULL || wrong_type(d, node, expected);
    int c = jp_peek(&d->p);
    if (c < 0) return at_end(d);
    if (c != 'n') return wrong_text(d, expected);
    return jp_ident(&d->p, "null") || from_parser(d);
}

// Matches a name against an enum's names or a union's variants.
static bool match_name(Dec *d, const Type *t, Str name, int *out) {
    if (t->kind == K_ENUM) return enum_value(t, name, out) || unknown_name(d, t, name);
    const Variant *v;
    if (!find_variant(d, t, name, &v)) return false;
    *out = v->value;
    return true;
}

// serde's deserialize_enum of a unit variant: "name" or {"name": null}.
static bool read_variant(Dec *d, const Type *t, const Json *node, int *out) {
    Str name;
    if (node) {
        if (node->type == J_STR) return match_name(d, t, node->s, out);
        if (node->type != J_OBJ) return wrong_type(d, node, "string or map");
        if (node->obj.len != 1) return derr(d, "invalid value: map, expected map with a single key");
        return match_name(d, t, node->obj.fields[0].key, out) && read_unit(d, &node->obj.fields[0].value, "unit");
    }
    int c = jp_peek(&d->p);
    if (c == '"') {
        if (!jp_string(&d->p, &name)) return from_parser(d);
        if (match_name(d, t, name, out)) return true;
        fix(d, nullptr);
        return false;
    }
    if (c != '{') {
        jp_fail_here(&d->p, c < 0 ? "EOF while parsing a value" : "expected value");
        return from_parser(d);
    }
    if (!enter(d)) return false;
    c = jp_peek(&d->p);
    if (c != '"') {
        jp_fail_here(&d->p, c < 0      ? "EOF while parsing an object"
                            : c == '}' ? "expected value"
                                       : "key must be a string");
        return from_parser(d);
    }
    if (!jp_string(&d->p, &name)) return from_parser(d);
    if (!match_name(d, t, name, out)) {
        fix(d, nullptr);
        return false;
    }
    if (!jp_colon(&d->p)) return from_parser(d);
    if (!read_unit(d, nullptr, "unit")) return false;
    c = jp_peek(&d->p);
    if (c != '}') {
        // serde_json places these two at the last byte read, not at the one it looked at.
        d->p.error = c < 0 ? "EOF while parsing an object" : "expected value";
        d->p.error_at = d->p.pos;
        return from_parser(d);
    }
    d->p.pos++;
    d->p.depth++;
    return true;
}

// ---- structs
static const Field *field_named(const Type *t, Str key) {
    for (const Field *f = t->fields; f->name; f++)
        if (!(f->flags & F_FLATTEN) && str_eq(str_from(f->name), key)) return f;
    return nullptr;
}

static bool unknown_field(Dec *d, const Type *t, Str key) {
    size_t n = 0, filled = 0;
    while (t->fields[n].name) n++;
    const char **names = NEW_N(d->a, const char *, n);
    for (size_t i = 0; i < n; i++)
        if (!(t->fields[i].flags & F_FLATTEN)) names[filled++] = t->fields[i].name;
    return unknown(d, "field", key, names, filled);
}

// A field that the document does not have.
static bool absent(Dec *d, const Field *f, void *out) {
    if (f->flags & F_DEFAULT) return true;
    Kind k = f->type->kind;
    if (k != K_OPT && k != K_OPT_STR && k != K_PTR && k != K_JSON) return derr(d, "missing field `%s`", f->name);
    memset(out, 0, f->type->size);
    return true;
}

static bool struct_from_seq(Dec *d, const Type *t, const char *name, Walk *w, void *out) {
    size_t count = 0, i = 0;
    while (t->fields[count].name) count++;
    for (const Field *f = t->fields; f->name; f++, i++) {
        bool more = false;
        if (!next_element(d, w, &more)) return false;
        if (!more) {
            if (f->flags & F_DEFAULT) continue;
            return derr(d, "invalid length %zu, expected %s with %zu element%s", i, name, count, count == 1 ? "" : "s");
        }
        if (!read_value(d, f->type, element(w), (char *)out + f->offset)) return false;
    }
    return !w->node || w->i == w->node->arr.len || too_long(d, w->node->arr.len, w->i);
}

static bool read_buffered(Dec *d, const Type *t, const Json *content, void *out) {
    bool before = d->content;
    d->content = true;
    bool ok = read_value(d, t, content, out);
    d->content = before;
    return ok;
}

// The fields that flattened members can read, as serde's FlatMapDeserializer hands them out.
static bool read_flat(Dec *d, const Type *t, Json *rest, void *out) {
    if (t->kind == K_PTR || t->kind == K_OPT) {
        // Rust's Option swallows what goes wrong in a flattened value.
        const Type *item = t->item;
        void *to = t->kind == K_PTR ? arena_alloc(d->a, item->size) : (char *)out + opt_offset(t);
        if (t->kind == K_OPT) memset(to, 0, item->size);
        bool some = read_flat(d, item, rest, to);
        if (t->kind == K_PTR)
            *(void **)out = some ? to : nullptr;
        else
            *(bool *)out = some;
        return true;
    }
    // A struct and an adjacently tagged union take the keys they know; an internally tagged one sees all that are left.
    Json view = json_obj();
    if (t->kind == K_UNION && !t->content) {
        view = *rest;
    } else {
        size_t kept = 0;
        for (size_t i = 0; i < rest->obj.len; i++) {
            JsonField field = rest->obj.fields[i];
            bool mine = t->kind == K_STRUCT
                            ? field_named(t, field.key) != nullptr
                            : str_eq(field.key, str_from(t->tag)) || str_eq(field.key, str_from(t->content));
            if (mine)
                keep(d, &view, field.key, field.value);
            else
                rest->obj.fields[kept++] = field;
        }
        rest->obj.len = kept;
    }
    return read_buffered(d, t, &view, out);
}

static bool struct_from_map(Dec *d, const Type *t, Walk *w, void *out) {
    size_t count = 0;
    bool flattens = false;
    for (const Field *f = t->fields; f->name; f++, count++) flattens |= (f->flags & F_FLATTEN) != 0;
    bool small[64] = {};
    bool *seen = count <= COUNT_OF(small) ? small : NEW_N(d->a, bool, count);
    Json rest = json_obj();
    for (;;) {
        Str key;
        bool more = false;
        const Json *value;
        if (!next_key(d, w, &key, &more)) return false;
        if (!more) break;
        const Field *f = field_named(t, key);
        if (f) {
            if (seen[f - t->fields]) return derr(d, "duplicate field `%s`", f->name);
            seen[f - t->fields] = true;
            if (!key_value(d, w, &value) || !read_value(d, f->type, value, (char *)out + f->offset)) return false;
        } else if (flattens) {
            Json content;
            if (!key_value(d, w, &value) || !buffer_value(d, value, &content)) return false;
            keep(d, &rest, key, content);
        } else if (t->deny_unknown) {
            return unknown_field(d, t, key);
        } else if (!key_value(d, w, &value) || !skip_value(d, value)) {
            return false;
        }
    }
    // serde reports every missing field of the struct itself before it looks into the flattened ones.
    for (const Field *f = t->fields; f->name; f++)
        if (!(f->flags & F_FLATTEN) && !seen[f - t->fields] && !absent(d, f, (char *)out + f->offset)) return false;
    for (const Field *f = t->fields; f->name; f++)
        if ((f->flags & F_FLATTEN) && !read_flat(d, f->type, &rest, (char *)out + f->offset)) return false;
    return true;
}

// `name` is what serde says it expected, like "struct Spool".
static bool read_struct(Dec *d, const Type *t, const char *name, const Json *node, void *out) {
    bool flattens = false;
    for (const Field *f = t->fields; f->name; f++) flattens |= (f->flags & F_FLATTEN) != 0;
    bool obj;
    if (node) {
        obj = node->type == J_OBJ;
        if (!obj && (node->type != J_ARR || flattens)) return wrong_type(d, node, name);
    } else {
        int c = jp_peek(&d->p);
        if (c < 0) return at_end(d);
        obj = c == '{';
        if (!obj && (c != '[' || flattens)) return wrong_text(d, name);
        if (!enter(d)) return false;
    }
    Walk w = walk(node);
    bool ok = obj ? struct_from_map(d, t, &w, out) : struct_from_seq(d, t, name, &w, out);
    return leave(d, node, obj, ok);
}

// ---- tagged unions
// Sets the tag. A body left over from another variant must not survive.
static void set_variant(const Type *t, const Variant *v, void *out) {
    if (tag_of(out) != v->value) memset((char *)out + t->union_offset, 0, t->size - t->union_offset);
    *(int *)out = v->value;
}

// "StreamId::PrintRequest" for the variant "print_request".
static Str rust_variant(Dec *d, const Type *t, const Variant *v) {
    Buf b = {};
    buf_fmt(&b, "%s::", t->name);
    bool upper = true;
    for (const char *c = v->name; *c; c++) {
        if (*c == '_') {
            upper = true;
            continue;
        }
        buf_char(&b, upper && *c >= 'a' && *c <= 'z' ? (char)(*c - 32) : *c);
        upper = false;
    }
    return buf_take(&b, d->a);
}

// The body of an internally tagged variant, from the buffered rest of the value.
static bool internal_body(Dec *d, const Type *t, const Variant *v, const Json *content, void *out) {
    set_variant(t, v, out);
    bool before = d->content;
    d->content = true;
    void *body = (char *)out + t->union_offset;
    bool ok = true;
    if (!v->body) {
        if (content->type == J_ARR && content->arr.len) ok = too_long(d, content->arr.len, 0);
    } else if (v->body->kind != K_STRUCT) {
        ok = read_value(d, v->body, content, body);
    } else {
        Str variant = rust_variant(d, t, v);
        ok = read_struct(d, v->body, str_fmt(d->a, "struct variant %.*s", STR_ARG(variant)).ptr, content, body);
    }
    d->content = before;
    return ok;
}

// Finds the tag and buffers everything else.
static bool internal_from_map(Dec *d, const Type *t, Walk *w, const Variant **v, Json *content) {
    for (;;) {
        Str key;
        bool more = false;
        const Json *value;
        if (!next_key(d, w, &key, &more)) return false;
        if (!more) break;
        bool is_tag = str_eq(key, str_from(t->tag));
        if (is_tag && *v) return derr(d, "duplicate field `%s`", t->tag);
        if (!key_value(d, w, &value)) return false;
        if (is_tag) {
            if (!read_tag(d, t, value, v)) return false;
        } else {
            Json item;
            if (!buffer_value(d, value, &item)) return false;
            keep(d, content, key, item);
        }
    }
    return *v || derr(d, "missing field `%s`", t->tag);
}

static bool internal_from_seq(Dec *d, const Type *t, Walk *w, const Variant **v, Json *content) {
    bool more = false;
    if (!next_element(d, w, &more)) return false;
    if (!more) return derr(d, "missing field `%s`", t->tag);
    if (!read_tag(d, t, element(w), v)) return false;
    for (;;) {
        Json item;
        if (!next_element(d, w, &more)) return false;
        if (!more) return true;
        if (!buffer_value(d, element(w), &item)) return false;
        json_push(d->a, content, item);
    }
}

// {"tag": "name", ...body's fields}, or ["name", ...body's fields].
static bool read_internal(Dec *d, const Type *t, const Json *node, void *out) {
    Str expected = str_fmt(d->a, "internally tagged enum %s", t->name);
    bool obj;
    if (node) {
        if (node->type != J_OBJ && node->type != J_ARR) return wrong_type(d, node, expected.ptr);
        obj = node->type == J_OBJ;
    } else {
        int c = jp_peek(&d->p);
        if (c < 0) return at_end(d);
        if (c != '{' && c != '[') return wrong_text(d, expected.ptr);
        obj = c == '{';
        if (!enter(d)) return false;
    }
    Walk w = walk(node);
    const Variant *v = nullptr;
    Json content = obj ? json_obj() : json_arr();
    bool ok = obj ? internal_from_map(d, t, &w, &v, &content) : internal_from_seq(d, t, &w, &v, &content);
    return leave(d, node, obj, ok) && v && internal_body(d, t, v, &content, out);
}

// The content of an adjacently tagged variant.
static bool adjacent_body(Dec *d, const Type *t, const Variant *v, const Json *node, void *out) {
    set_variant(t, v, out);
    if (v->body) return read_value(d, v->body, node, (char *)out + t->union_offset);
    Str variant = rust_variant(d, t, v);
    Str expected = str_fmt(d->a, "unit variant %.*s", STR_ARG(variant));
    if (node) return node->type == J_NULL || wrong_type(d, node, expected.ptr);
    int c = jp_peek(&d->p);
    if (c < 0) return at_end(d);
    if (c == 'n') return jp_ident(&d->p, "null") || from_parser(d);
    if (c != '[' && c != '{') return wrong_text(d, expected.ptr);
    if (!enter(d)) return false;
    Json seen = c == '[' ? json_arr() : json_obj();
    wrong_type(d, &seen, expected.ptr);
    return leave(d, nullptr, c == '{', false);
}

typedef enum TagKey { KEY_TAG, KEY_CONTENT, KEY_NONE } TagKey;

// Moves to the next "tag" or "content" key, skipping all others.
static bool next_tag_key(Dec *d, const Type *t, Walk *w, TagKey *out) {
    for (;;) {
        Str key;
        bool more = false;
        const Json *value;
        if (!next_key(d, w, &key, &more)) return false;
        *out = !more ? KEY_NONE : str_eq(key, str_from(t->tag)) ? KEY_TAG : KEY_CONTENT;
        if (!more || *out == KEY_TAG || str_eq(key, str_from(t->content))) return true;
        if (!key_value(d, w, &value) || !skip_value(d, value)) return false;
    }
}

static bool adjacent_tag(Dec *d, const Type *t, Walk *w, const Variant **v) {
    const Json *value;
    int tag;
    if (!key_value(d, w, &value) || !read_variant(d, t, value, &tag)) return false;
    *v = variant_of(t, tag);
    return *v != nullptr;
}

static bool no_more_keys(Dec *d, const Type *t, Walk *w) {
    TagKey key;
    if (!next_tag_key(d, t, w, &key)) return false;
    return key == KEY_NONE || derr(d, "duplicate field `%s`", key == KEY_TAG ? t->tag : t->content);
}

static bool adjacent_from_map(Dec *d, const Type *t, Walk *w, void *out) {
    TagKey key;
    const Variant *v;
    const Json *value;
    if (!next_tag_key(d, t, w, &key)) return false;
    if (key == KEY_NONE) return derr(d, "missing field `%s`", t->tag);
    if (key == KEY_TAG) {
        if (!adjacent_tag(d, t, w, &v) || !next_tag_key(d, t, w, &key)) return false;
        if (key == KEY_TAG) return derr(d, "duplicate field `%s`", t->tag);
        if (key == KEY_CONTENT)
            return key_value(d, w, &value) && adjacent_body(d, t, v, value, out) && no_more_keys(d, t, w);
        // No content: fine for a variant without a body, or one whose body may be absent.
        Kind k = v->body ? v->body->kind : K_OPT;
        if (k != K_OPT && k != K_OPT_STR && k != K_PTR) return derr(d, "missing field `%s`", t->content);
        set_variant(t, v, out);
        if (v->body) memset((char *)out + t->union_offset, 0, v->body->size);
        return true;
    }
    Json content;
    if (!key_value(d, w, &value) || !buffer_value(d, value, &content) || !next_tag_key(d, t, w, &key)) return false;
    if (key == KEY_CONTENT) return derr(d, "duplicate field `%s`", t->content);
    if (key == KEY_NONE) return derr(d, "missing field `%s`", t->tag);
    if (!adjacent_tag(d, t, w, &v)) return false;
    bool before = d->content;
    d->content = true;
    bool ok = adjacent_body(d, t, v, &content, out);
    d->content = before;
    return ok && no_more_keys(d, t, w);
}

static bool adjacent_from_seq(Dec *d, const Type *t, Walk *w, Str expected, void *out) {
    bool more = false;
    const Variant *v = nullptr;
    if (!next_element(d, w, &more)) return false;
    if (!more) return derr(d, "invalid length 0, expected %.*s", STR_ARG(expected));
    if (!read_tag(d, t, element(w), &v) || !v || !next_element(d, w, &more)) return false;
    if (!more) return derr(d, "invalid length 1, expected %.*s", STR_ARG(expected));
    return adjacent_body(d, t, v, element(w), out);
}

// {"tag": "name", "content": body}, or ["name", body].
static bool read_adjacent(Dec *d, const Type *t, const Json *node, void *out) {
    Str expected = str_fmt(d->a, "adjacently tagged enum %s", t->name);
    bool obj;
    if (node) {
        if (node->type != J_OBJ && node->type != J_ARR) return wrong_type(d, node, expected.ptr);
        obj = node->type == J_OBJ;
    } else {
        int c = jp_peek(&d->p);
        if (c < 0) return at_end(d);
        if (c != '{' && c != '[') return wrong_text(d, expected.ptr);
        obj = c == '{';
        if (!enter(d)) return false;
    }
    Walk w = walk(node);
    bool ok;
    if (obj) {
        ok = adjacent_from_map(d, t, &w, out);
    } else {
        ok = adjacent_from_seq(d, t, &w, expected, out);
        if (ok && node && w.i < node->arr.len) ok = too_long(d, node->arr.len, w.i);
    }
    return leave(d, node, obj, ok);
}

// ---- lists and maps
static bool list_items(Dec *d, const Type *t, Walk *w, AnyList *out) {
    size_t size = stride(t), cap = 0;
    *out = (AnyList){};
    if (w->node && w->node->arr.len) {
        cap = w->node->arr.len;
        out->items = arena_array(d->a, cap, size);
    }
    for (;;) {
        bool more = false;
        if (!next_element(d, w, &more)) return false;
        if (!more) break;
        if (out->len == cap) out->items = list_grow_(d->a, out->items, &cap, size);
        out->cap = cap;
        if (!read_value(d, t->item, element(w), out->items + out->len * size)) return false;
        out->len++;
    }
    out->cap = cap;
    return true;
}

static bool fixed_items(Dec *d, const Type *t, Walk *w, char *out) {
    for (size_t i = 0; i < t->count; i++) {
        bool more = false;
        if (!next_element(d, w, &more)) return false;
        if (!more) return derr(d, "invalid length %zu, expected an array of length %zu", i, t->count);
        if (!read_value(d, t->item, element(w), out + i * stride(t))) return false;
    }
    return !w->node || w->i == w->node->arr.len || too_long(d, w->node->arr.len, w->i);
}

static bool read_array(Dec *d, const Type *t, const Json *node, void *out) {
    char expected[64] = "a sequence";
    if (t->kind == K_FIXED) snprintf(expected, sizeof(expected), "an array of length %zu", t->count);
    if (node) {
        if (node->type != J_ARR) return wrong_type(d, node, expected);
    } else {
        int c = jp_peek(&d->p);
        if (c < 0) return at_end(d);
        if (c != '[') return wrong_text(d, expected);
        if (!enter(d)) return false;
    }
    Walk w = walk(node);
    bool ok = t->kind == K_FIXED ? fixed_items(d, t, &w, out) : list_items(d, t, &w, out);
    return leave(d, node, false, ok);
}

static int by_key_then_place(const void *a, const void *b, void *pairs) {
    size_t i = *(const size_t *)a, j = *(const size_t *)b;
    const StrPair *p = pairs;
    int c = str_cmp(p[i].key, p[j].key);
    return c ? c : (i > j) - (i < j);
}

// Sorts by key once at the end, the last of equal keys winning: inserting one by one could take quadratic time.
static void sort_map(Dec *d, StrMap *m) {
    size_t i = 1;
    while (i < m->len && str_cmp(m->items[i - 1].key, m->items[i].key) < 0) i++;
    if (i >= m->len) return;
    size_t *order = NEW_N(d->a, size_t, m->len);
    for (i = 0; i < m->len; i++) order[i] = i;
    sort_with(order, m->len, sizeof(*order), by_key_then_place, m->items);
    StrPair *sorted = NEW_N(d->a, StrPair, m->len);
    size_t n = 0;
    for (i = 0; i < m->len; i++)
        if (i + 1 == m->len || !str_eq(m->items[order[i]].key, m->items[order[i + 1]].key))
            sorted[n++] = m->items[order[i]];
    *m = (StrMap){sorted, n, m->len};
}

static bool map_items(Dec *d, Walk *w, StrMap *out) {
    for (;;) {
        StrPair pair;
        bool more = false;
        const Json *value;
        if (!next_key(d, w, &pair.key, &more)) return false;
        if (!more) return true;
        if (!key_value(d, w, &value) || !read_string(d, value, "a string", &pair.value)) return false;
        list_push(d->a, out, pair);
    }
}

static bool read_strmap(Dec *d, const Json *node, StrMap *out) {
    if (node) {
        if (node->type != J_OBJ) return wrong_type(d, node, "a map");
    } else {
        int c = jp_peek(&d->p);
        if (c < 0) return at_end(d);
        if (c != '{') return wrong_text(d, "a map");
        if (!enter(d)) return false;
    }
    Walk w = walk(node);
    *out = (StrMap){};
    bool ok = map_items(d, &w, out);
    if (ok) sort_map(d, out);
    return leave(d, node, true, ok);
}

// Option<T>: whether there is a value to read.
static bool read_some(Dec *d, const Json *node, bool *some) {
    if (node) {
        *some = node->type != J_NULL;
        return true;
    }
    *some = jp_peek(&d->p) != 'n';
    return *some || jp_ident(&d->p, "null") || from_parser(d);
}

// Buffered objects keep repeated keys; a serde_json map read from them does not.
static void drop_repeats(Json *v) {
    if (v->type == J_ARR)
        for (size_t i = 0; i < v->arr.len; i++) drop_repeats(&v->arr.items[i]);
    if (v->type != J_OBJ) return;
    v->obj.len = json_dedupe(v->obj.fields, v->obj.len);
    for (size_t i = 0; i < v->obj.len; i++) drop_repeats(&v->obj.fields[i].value);
}

static bool read_value(Dec *d, const Type *t, const Json *node, void *out) {
    bool some = false;
    switch (t->kind) {
    case K_BOOL: {
        if (read_bool(d, node, out)) return true;
        fix(d, node);
        return false;
    }
    case K_I32:
    case K_U32:
    case K_I64:
    case K_U64:
    case K_USIZE:
    case K_F32:
    case K_F64: return read_number(d, t, node, out);
    case K_STR: return read_string(d, node, "a string", out);
    case K_OPT_STR:
        if (!read_some(d, node, &some)) return false;
        if (some) return read_string(d, node, "a string", out);
        *(Str *)out = STR_NONE;
        return true;
    case K_OPT: {
        if (!read_some(d, node, &some)) return false;
        *(bool *)out = some;
        void *value = (char *)out + opt_offset(t);
        memset(value, 0, t->item->size);
        return !some || read_value(d, t->item, node, value);
    }
    case K_PTR: {
        if (!read_some(d, node, &some)) return false;
        void *value = some ? arena_alloc(d->a, t->item->size) : nullptr;
        *(void **)out = value;
        return !some || read_value(d, t->item, node, value);
    }
    case K_ENUM: return read_variant(d, t, node, out);
    case K_STRUCT: {
        Str expected = str_fmt(d->a, "struct %s", t->name);
        return read_struct(d, t, expected.ptr, node, out);
    }
    case K_UNION: return t->content ? read_adjacent(d, t, node, out) : read_internal(d, t, node, out);
    case K_LIST:
    case K_FIXED: return read_array(d, t, node, out);
    case K_STRMAP: return read_strmap(d, node, out);
    case K_JSON:
        if (!node) {
            if (!jp_value(&d->p, out)) return from_parser(d);
            return true;
        }
        *(Json *)out = json_copy(d->a, node);
        if (d->content) drop_repeats(out);
        return true;
    }
    return false;
}

bool type_read(Arena *a, const Type *t, const Json *v, void *out, Err *err) {
    Dec d = {.a = a};
    Json none = json_null();
    if (read_value(&d, t, v ? v : &none, out)) return true;
    if (err) *err = (Err){0, d.msg};
    return false;
}

bool type_parse(Arena *a, const Type *t, Str text, void *out, Err *err) {
    if (text.len >= UINT32_MAX) return fail(a, err, 0, "JSON document too large");
    Dec d = {.a = a};
    jp_init(&d.p, a, text);
    bool ok = read_value(&d, t, nullptr, out);
    if (ok && jp_peek(&d.p) >= 0) {
        jp_fail_here(&d.p, "trailing characters");
        ok = from_parser(&d);
    }
    jp_free(&d.p);
    if (ok) return true;
    if (!d.positioned) {
        if (err) *err = (Err){0, d.msg};
        return false;
    }
    size_t line, column;
    jp_position(&d.p, d.at, &line, &column);
    return fail(a, err, 0, "%.*s at line %zu column %zu", STR_ARG(d.msg), line, column);
}

// ---- copying and comparing ------------------------------------------------------------------------------------------
// Replaces every pointer of `value`, which already holds a byte copy, with a copy of what it points to.
static void own(Arena *a, const Type *t, void *value) {
    switch (t->kind) {
    case K_STR:
    case K_OPT_STR: *(Str *)value = str_dup(a, *(Str *)value); break;
    case K_OPT:
        if (*(bool *)value) own(a, t->item, (char *)value + opt_offset(t));
        break;
    case K_PTR:
        if (*(void **)value) {
            *(void **)value = arena_copy(a, *(void **)value, t->item->size);
            own(a, t->item, *(void **)value);
        }
        break;
    case K_STRUCT:
        for (const Field *f = t->fields; f->name; f++) own(a, f->type, (char *)value + f->offset);
        break;
    case K_UNION: {
        const Variant *v = variant_of(t, tag_of(value));
        if (v && v->body) own(a, v->body, (char *)value + t->union_offset);
        break;
    }
    case K_LIST: {
        AnyList *list = value;
        list->cap = list->len;
        if (!list->len) {
            list->items = nullptr;
            break;
        }
        list->items = arena_copy(a, list->items, list->len * stride(t));
        for (size_t i = 0; i < list->len; i++) own(a, t->item, list->items + i * stride(t));
        break;
    }
    case K_FIXED:
        for (size_t i = 0; i < t->count; i++) own(a, t->item, (char *)value + i * stride(t));
        break;
    case K_STRMAP: {
        StrMap *m = value;
        m->cap = m->len;
        m->items = m->len ? arena_copy(a, m->items, m->len * sizeof(StrPair)) : nullptr;
        for (size_t i = 0; i < m->len; i++)
            m->items[i] = (StrPair){str_dup(a, m->items[i].key), str_dup(a, m->items[i].value)};
        break;
    }
    case K_JSON: *(Json *)value = json_copy(a, value); break;
    default: break;
    }
}

void type_copy(Arena *a, const Type *t, void *out, const void *value) {
    if (out != value) memcpy(out, value, t->size);
    own(a, t, out);
}

static bool same_items(const Type *t, const char *a, const char *b, size_t n) {
    for (size_t i = 0; i < n; i++)
        if (!type_eq(t->item, a + i * stride(t), b + i * stride(t))) return false;
    return true;
}

bool type_eq(const Type *t, const void *a, const void *b) {
    switch (t->kind) {
    case K_BOOL: return *(const bool *)a == *(const bool *)b;
    case K_I32:
    case K_U32:
    case K_ENUM: return *(const int32_t *)a == *(const int32_t *)b;
    case K_I64:
    case K_U64: return *(const int64_t *)a == *(const int64_t *)b;
    case K_USIZE: return *(const size_t *)a == *(const size_t *)b;
    case K_F32: return *(const float *)a == *(const float *)b;
    case K_F64: return *(const double *)a == *(const double *)b;
    case K_STR: return str_eq(*(const Str *)a, *(const Str *)b);
    case K_OPT_STR: {
        Str x = *(const Str *)a, y = *(const Str *)b;
        return str_is_some(x) == str_is_some(y) && str_eq(x, y);
    }
    case K_OPT: {
        bool has = *(const bool *)a;
        return has == *(const bool *)b &&
               (!has || type_eq(t->item, (const char *)a + opt_offset(t), (const char *)b + opt_offset(t)));
    }
    case K_PTR: {
        const void *x = *(void *const *)a, *y = *(void *const *)b;
        return x && y ? type_eq(t->item, x, y) : x == y;
    }
    case K_STRUCT:
        for (const Field *f = t->fields; f->name; f++)
            if (!type_eq(f->type, (const char *)a + f->offset, (const char *)b + f->offset)) return false;
        return true;
    case K_UNION: {
        if (tag_of(a) != tag_of(b)) return false;
        const Variant *v = variant_of(t, tag_of(a));
        return !v || !v->body || type_eq(v->body, (const char *)a + t->union_offset, (const char *)b + t->union_offset);
    }
    case K_LIST: {
        const AnyList *x = a, *y = b;
        return x->len == y->len && same_items(t, x->items, y->items, x->len);
    }
    case K_FIXED: return same_items(t, a, b, t->count);
    case K_STRMAP: {
        const StrMap *x = a, *y = b;
        if (x->len != y->len) return false;
        for (size_t i = 0; i < x->len; i++)
            if (!str_eq(x->items[i].key, y->items[i].key) || !str_eq(x->items[i].value, y->items[i].value))
                return false;
        return true;
    }
    case K_JSON: return json_eq(a, b);
    }
    return false;
}
