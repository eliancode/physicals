// TOML 1.0 into a Json tree. Errors have the shape of the Rust `toml` 0.8 crate, and the rules about redefining tables
// follow its parser (toml_edit), or the specification where toml_edit is more lenient.
#include "base/text.h"

#include <assert.h>
#include <math.h>
#include <stdio.h>

enum {
    MAX_NEST = 80,  // of values, and segments of one key: toml_edit's limit
    INDEX_FROM = 8, // tables with more keys than this are looked up through a hash table
};

typedef enum NodeKind { N_VALUE, N_TABLE, N_TABLE_ARRAY } NodeKind;
typedef struct Node Node;
typedef struct Entry {
    Str key;
    Node *node;
} Entry;
struct Node {
    NodeKind kind;
    bool implicit;       // a table that no header has defined: created by a longer header or by a dotted key
    bool dotted;         // created by a dotted key
    bool sealed;         // a dotted key has gone through it, so no header may define it any more
    Json value;          // N_VALUE
    LIST(Entry) entries; // N_TABLE
    Index *index;
    size_t indexed;
    LIST(Node *) tables; // N_TABLE_ARRAY
};

typedef LIST(Str) Key;

typedef struct Parser {
    Arena *a;
    Str src;
    size_t pos;
    int nest;
    Err *err;
} Parser;

// ---- errors ---------------------------------------------------------------------------------------------------------

[[gnu::format(printf, 4, 5)]] static bool fail_at(Parser *p, size_t at, size_t span, const char *fmt, ...) {
    if (!p->err) return false;
    va_list args;
    va_start(args, fmt);
    Str what = str_vfmt(p->a, fmt, args);
    va_end(args);

    // The position as the `toml` crate computes it: past the end counts from the last byte.
    const char *s = p->src.ptr;
    size_t index = 0, extra = at;
    if (p->src.len > 0) {
        index = MIN(at, p->src.len - 1);
        extra = at - index;
    }
    size_t line = 1, start = 0;
    for (size_t i = 0; i < index; i++)
        if (s[i] == '\n') line++, start = i + 1;
    size_t column = extra;
    if (p->src.len > 0)
        for (size_t i = start; i < index; i++)
            if (((unsigned char)s[i] & 0xC0U) != 0x80U) column++;
    size_t end = start;
    while (end < p->src.len && s[end] != '\n') end++;
    Str content = {p->src.len ? s + start : "", end - start};
    if (content.len && content.ptr[content.len - 1] == '\r') content.len--;

    Buf b = {};
    int gutter = snprintf(nullptr, 0, "%zu", line);
    buf_fmt(&b, "TOML parse error at line %zu, column %zu\n", line, column + 1);
    buf_fmt(&b, "%*s|\n", gutter + 1, "");
    buf_fmt(&b, "%zu | ", line);
    buf_str(&b, content);
    buf_fmt(&b, "\n%*s|", gutter + 1, "");
    for (size_t i = 0; i <= column; i++) buf_char(&b, ' ');
    size_t rest = content.len > column ? content.len - column : 0;
    size_t marks = MIN(span, rest);
    for (size_t i = 0; i < MAX(marks, 1); i++) buf_char(&b, '^');
    buf_char(&b, '\n');
    buf_str(&b, what);
    buf_char(&b, '\n');
    p->err->kind = 0;
    p->err->msg = buf_take(&b, p->a);
    return false;
}

#define FAIL_HERE(p, ...) fail_at((p), (p)->pos, 1, __VA_ARGS__)

// ---- white space, comments, newlines --------------------------------------------------------------------------------

static int peek_at(const Parser *p, size_t ahead) {
    return p->pos + ahead < p->src.len ? (unsigned char)p->src.ptr[p->pos + ahead] : -1;
}
static int peek(const Parser *p) { return peek_at(p, 0); }
static bool eat(Parser *p, char c) {
    if (peek(p) != (unsigned char)c) return false;
    p->pos++;
    return true;
}
static void skip_ws(Parser *p) {
    while (peek(p) == ' ' || peek(p) == '\t') p->pos++;
}
static bool is_control(int c) { return (c >= 0 && c < 0x20 && c != '\t') || c == 0x7F; }
static size_t newline_len(const Parser *p) {
    if (peek(p) == '\n') return 1;
    return peek(p) == '\r' && peek_at(p, 1) == '\n' ? 2 : 0;
}

static bool skip_comment(Parser *p) {
    if (!eat(p, '#')) return true;
    while (p->pos < p->src.len && !newline_len(p)) {
        if (is_control(peek(p))) return FAIL_HERE(p, "invalid character in a comment");
        p->pos++;
    }
    return true;
}
// The rest of a line after a header or a value.
static bool line_end(Parser *p) {
    skip_ws(p);
    if (!skip_comment(p)) return false;
    size_t n = newline_len(p);
    if (!n && p->pos < p->src.len) return FAIL_HERE(p, "expected newline, `#`");
    p->pos += n;
    return true;
}
static bool skip_blank(Parser *p) {
    for (;;) {
        skip_ws(p);
        if (!skip_comment(p)) return false;
        size_t n = newline_len(p);
        if (!n) return true;
        p->pos += n;
    }
}

// ---- strings --------------------------------------------------------------------------------------------------------

static int hex_value(int c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

// After a backslash in a basic string.
static bool escape(Parser *p, Buf *out) {
    int c = peek(p), digits = 0;
    char plain = 0;
    switch (c) {
    case 'b': plain = '\b'; break;
    case 't': plain = '\t'; break;
    case 'n': plain = '\n'; break;
    case 'f': plain = '\f'; break;
    case 'r': plain = '\r'; break;
    case '"': plain = '"'; break;
    case '\\': plain = '\\'; break;
    case 'u': digits = 4; break;
    case 'U': digits = 8; break;
    default: return FAIL_HERE(p, "invalid escape sequence");
    }
    p->pos++;
    if (!digits) {
        buf_char(out, plain);
        return true;
    }
    uint32_t cp = 0;
    for (int i = 0; i < digits; i++, p->pos++) {
        int v = hex_value(peek(p));
        if (v < 0) return FAIL_HERE(p, "invalid unicode %d-digit hex code", digits);
        cp = cp << 4U | (uint32_t)v;
    }
    if (cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF))
        return fail_at(p, p->pos - (size_t)digits, (size_t)digits, "invalid unicode scalar value");
    char bytes[4];
    buf_add(out, bytes, utf8_encode(cp, bytes));
    return true;
}

// A backslash at the end of a line swallows all white space and newlines up to the next character.
static bool line_continuation(Parser *p) {
    size_t at = p->pos;
    skip_ws(p);
    if (!newline_len(p)) {
        p->pos = at;
        return false;
    }
    for (;;) {
        skip_ws(p);
        size_t n = newline_len(p);
        if (!n) return true;
        p->pos += n;
    }
}

static bool string_body(Parser *p, char quote, bool multiline, Buf *out) {
    const char *kind = quote == '"' ? "basic" : "literal";
    if (multiline) p->pos += newline_len(p); // a newline right after the opening quotes is not part of the string
    for (;;) {
        int c = peek(p);
        if (c < 0) return FAIL_HERE(p, "invalid %s%s string", multiline ? "multiline " : "", kind);
        if (c == (unsigned char)quote) {
            if (!multiline) {
                p->pos++;
                return true;
            }
            size_t run = 0;
            while (run < 6 && peek_at(p, run) == c) run++;
            if (run >= 6) return fail_at(p, p->pos + 5, 1, "too many quotes at the end of a multiline string");
            // Up to two quotes may stand right before the closing three.
            for (size_t i = run >= 3 ? 3 : 0; i < run; i++) buf_char(out, quote);
            p->pos += run;
            if (run >= 3) return true;
            continue;
        }
        size_t n = newline_len(p);
        if (n && multiline) {
            buf_char(out, '\n');
            p->pos += n;
            continue;
        }
        if (is_control(c)) return FAIL_HERE(p, "invalid %s%s string", multiline ? "multiline " : "", kind);
        p->pos++;
        if (c == '\\' && quote == '"') {
            if (multiline && line_continuation(p)) continue;
            if (!escape(p, out)) return false;
            continue;
        }
        buf_char(out, (char)c);
    }
}

// At a quote. A key cannot be a multiline string.
static bool parse_string(Parser *p, bool allow_multiline, Str *out) {
    char quote = p->src.ptr[p->pos];
    bool multiline = allow_multiline && peek_at(p, 1) == quote && peek_at(p, 2) == quote;
    p->pos += multiline ? 3 : 1;
    Buf b = {};
    bool ok = string_body(p, quote, multiline, &b);
    if (ok) *out = str_dup(p->a, buf_view(&b));
    buf_free(&b);
    return ok;
}

// ---- keys -----------------------------------------------------------------------------------------------------------

static bool is_bare(int c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
}

// Segments separated by dots, with the white space around each of them.
static bool parse_key(Parser *p, Key *key) {
    for (;;) {
        skip_ws(p);
        Str part;
        if (peek(p) == '"' || peek(p) == '\'') {
            if (!parse_string(p, false, &part)) return false;
        } else {
            size_t from = p->pos;
            while (is_bare(peek(p))) p->pos++;
            if (p->pos == from) return FAIL_HERE(p, "invalid key");
            part = str_dup(p->a, str_sub(p->src, from, p->pos));
        }
        if (key->len + 1 >= MAX_NEST) return FAIL_HERE(p, "recursion limit exceeded");
        list_push(p->a, key, part);
        skip_ws(p);
        if (!eat(p, '.')) return true;
    }
}

static Str key_text(Parser *p, const Key *key, size_t count) { return str_join(p->a, key->items, count, S(".")); }

// ---- tables ---------------------------------------------------------------------------------------------------------

static Node *new_node(Parser *p, NodeKind kind) {
    Node *n = NEW(p->a, Node);
    n->kind = kind;
    return n;
}

static Node *find(Parser *p, Node *table, Str key) {
    if (table->entries.len > INDEX_FROM) {
        if (!table->index) table->index = index_new(p->a, table->entries.len * 2);
        for (; table->indexed < table->entries.len; table->indexed++)
            index_put(table->index, table->entries.items[table->indexed].key, table->indexed);
        size_t at;
        return index_get(table->index, key, &at) ? table->entries.items[at].node : nullptr;
    }
    list_for(Entry, e, &table->entries) if (str_eq(e->key, key)) return e->node;
    return nullptr;
}

static void add(Parser *p, Node *table, Str key, Node *node) { list_push(p->a, &table->entries, (Entry){key, node}); }

static const char *value_type(const Json *v) {
    switch (v->type) {
    case J_BOOL: return "boolean";
    case J_INT:
    case J_UINT: return "integer";
    case J_FLOAT: return "float";
    case J_ARR: return "array";
    case J_OBJ: return "inline table";
    default: return "string";
    }
}

// Walks the first `count` segments of `key` from `table`, creating the tables that are missing. `dotted` says the
// segments belong to a dotted key and not to a header.
static Node *descend(Parser *p, Node *table, const Key *key, size_t count, bool dotted, size_t at) {
    for (size_t i = 0; i < count; i++) {
        Str part = key->items[i];
        Node *child = find(p, table, part);
        if (!child) {
            child = new_node(p, N_TABLE);
            child->implicit = true;
            child->dotted = dotted;
            add(p, table, part, child);
        } else if (child->kind == N_VALUE) {
            fail_at(p, at, 1, "dotted key `%.*s` attempted to extend non-table type (%s)",
                    STR_ARG(key_text(p, key, i + 1)), value_type(&child->value));
            return nullptr;
        } else if (child->kind == N_TABLE_ARRAY) {
            if (dotted) {
                fail_at(p, at, 1, "duplicate key `%.*s`", STR_ARG(part));
                return nullptr;
            }
            child = child->tables.items[child->tables.len - 1];
        } else if (dotted) {
            if (!child->implicit) {
                fail_at(p, at, 1, "duplicate key `%.*s`", STR_ARG(part));
                return nullptr;
            }
            child->sealed = true;
        }
        table = child;
    }
    return table;
}

static bool duplicate(Parser *p, size_t at, Str key, const Key *table, size_t count) {
    if (count == 0) return fail_at(p, at, 1, "duplicate key `%.*s` in document root", STR_ARG(key));
    return fail_at(p, at, 1, "duplicate key `%.*s` in table `%.*s`", STR_ARG(key), STR_ARG(key_text(p, table, count)));
}

// `key = value` inside `table`, which the header `section` opened (empty for the root and for inline tables).
static bool insert(Parser *p, Node *table, const Key *section, const Key *key, Json value, size_t at) {
    assert(key->items && key->len > 0); // parse_key gives at least one segment
    Node *target = descend(p, table, key, key->len - 1, true, at);
    if (!target) return false;
    Str last = key->items[key->len - 1];
    // A dotted key may only add to tables made by dotted keys.
    if (target->dotted == (key->len == 1)) return fail_at(p, at, 1, "duplicate key `%.*s`", STR_ARG(last));
    if (find(p, target, last)) return duplicate(p, at, last, section, section->len);
    Node *node = new_node(p, N_VALUE);
    node->value = value;
    add(p, target, last, node);
    return true;
}

// `[key]` or `[[key]]`: the table that the following lines fill.
static Node *open_table(Parser *p, Node *root, const Key *key, bool array, size_t at) {
    assert(key->items && key->len > 0); // parse_key gives at least one segment
    Node *parent = descend(p, root, key, key->len - 1, false, at);
    if (!parent) return nullptr;
    Str last = key->items[key->len - 1];
    Node *child = find(p, parent, last);
    if (array) {
        if (!child) {
            child = new_node(p, N_TABLE_ARRAY);
            add(p, parent, last, child);
        } else if (child->kind != N_TABLE_ARRAY) {
            duplicate(p, at, last, key, key->len - 1);
            return nullptr;
        }
        Node *table = new_node(p, N_TABLE);
        list_push(p->a, &child->tables, table);
        return table;
    }
    if (!child) {
        child = new_node(p, N_TABLE);
        add(p, parent, last, child);
    } else if (child->kind != N_TABLE || !child->implicit || child->dotted || child->sealed) {
        duplicate(p, at, last, key, key->len - 1);
        return nullptr;
    }
    child->implicit = false;
    return child;
}

static Json to_json(Parser *p, const Node *n) {
    if (n->kind == N_VALUE) return n->value;
    Json j = {};
    if (n->kind == N_TABLE) {
        j.type = J_OBJ;
        j.obj.len = j.obj.cap = n->entries.len;
        j.obj.fields = NEW_N(p->a, JsonField, n->entries.len);
        for (size_t i = 0; i < n->entries.len; i++)
            j.obj.fields[i] = (JsonField){n->entries.items[i].key, to_json(p, n->entries.items[i].node)};
    } else {
        j.type = J_ARR;
        j.arr.len = j.arr.cap = n->tables.len;
        j.arr.items = NEW_N(p->a, Json, n->tables.len);
        for (size_t i = 0; i < n->tables.len; i++) j.arr.items[i] = to_json(p, n->tables.items[i]);
    }
    return j;
}

// ---- numbers, dates and times ---------------------------------------------------------------------------------------

static bool is_digit(int c) { return c >= '0' && c <= '9'; }

// `count` digits at *at, as a number; -1 when they are not there.
static int digits(Str s, size_t *at, int count) {
    int v = 0;
    for (int i = 0; i < count; i++, (*at)++) {
        if (*at >= s.len || !is_digit(s.ptr[*at])) return -1;
        v = v * 10 + (s.ptr[*at] - '0');
    }
    return v;
}
static bool literal(Str s, size_t *at, char c) {
    if (*at >= s.len || s.ptr[*at] != c) return false;
    (*at)++;
    return true;
}

static bool time_of_day(Str s, size_t *at) {
    int hour = digits(s, at, 2);
    if (hour < 0 || hour > 23 || !literal(s, at, ':')) return false;
    int minute = digits(s, at, 2);
    if (minute < 0 || minute > 59 || !literal(s, at, ':')) return false;
    int second = digits(s, at, 2);
    if (second < 0 || second > 60) return false;
    if (literal(s, at, '.')) {
        size_t from = *at;
        while (*at < s.len && is_digit(s.ptr[*at])) (*at)++;
        if (*at == from) return false;
    }
    return true;
}

static bool date_time(Str s) {
    size_t at = 0;
    if (s.len > 2 && s.ptr[2] == ':') return time_of_day(s, &at) && at == s.len;
    int year = digits(s, &at, 4);
    if (year < 0 || !literal(s, &at, '-')) return false;
    int month = digits(s, &at, 2);
    if (month < 1 || month > 12 || !literal(s, &at, '-')) return false;
    int day = digits(s, &at, 2);
    static const int days[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    bool leap = year % 4 == 0 && (year % 100 != 0 || year % 400 == 0);
    if (day < 1 || day > days[month - 1] + (month == 2 && leap)) return false;
    if (at == s.len) return true;
    if (!literal(s, &at, 'T') && !literal(s, &at, 't') && !literal(s, &at, ' ')) return false;
    if (!time_of_day(s, &at)) return false;
    if (at == s.len) return true;
    if (literal(s, &at, 'Z') || literal(s, &at, 'z')) return at == s.len;
    if (!literal(s, &at, '+') && !literal(s, &at, '-')) return false;
    int hour = digits(s, &at, 2);
    if (hour < 0 || hour > 23 || !literal(s, &at, ':')) return false;
    int minute = digits(s, &at, 2);
    return minute >= 0 && minute <= 59 && at == s.len;
}

// Digits of `base` with single underscores between them, copied into `out` without the underscores.
static bool digit_run(Str s, size_t *at, int base, Buf *out) {
    bool any = false;
    while (*at < s.len) {
        char c = s.ptr[*at];
        if (c == '_') {
            int next = *at + 1 < s.len ? hex_value((unsigned char)s.ptr[*at + 1]) : -1;
            if (!any || next < 0 || next >= base) return false;
            (*at)++;
            continue;
        }
        int v = hex_value((unsigned char)c);
        if (v < 0 || v >= base) break;
        buf_char(out, c);
        any = true;
        (*at)++;
    }
    return any;
}

static bool number(Parser *p, Str s, size_t start, Buf *clean, Json *out) {
    size_t at = 0;
    bool negative = s.len && s.ptr[0] == '-';
    if (s.len && (s.ptr[0] == '+' || s.ptr[0] == '-')) at++;
    Str body = str_from_pos(s, at);
    if (str_eq(body, S("inf")) || str_eq(body, S("nan"))) {
        double v = body.ptr[0] == 'i' ? (double)INFINITY : (double)NAN;
        *out = (Json){.type = J_FLOAT, .f = negative ? -v : v};
        return true;
    }

    int base = 10;
    if (body.len >= 2 && body.ptr[0] == '0') {
        char k = body.ptr[1];
        base = k == 'x' ? 16 : k == 'o' ? 8 : k == 'b' ? 2 : 10;
    }
    if (base != 10) {
        if (at != 0) return fail_at(p, start, s.len, "invalid integer: a sign needs a decimal number");
        at += 2;
    }
    if (negative) buf_char(clean, '-');
    size_t first = at;
    if (!digit_run(s, &at, base, clean)) return fail_at(p, start, s.len, "invalid value");
    if (base == 10 && s.ptr[first] == '0' && at - first > 1) return fail_at(p, start, s.len, "invalid leading zero");

    bool is_float = false;
    if (base == 10 && literal(s, &at, '.')) {
        is_float = true;
        buf_char(clean, '.');
        if (!digit_run(s, &at, 10, clean)) return fail_at(p, start + at, 1, "invalid floating-point number");
    }
    if (base == 10 && (literal(s, &at, 'e') || literal(s, &at, 'E'))) {
        is_float = true;
        buf_char(clean, 'e');
        if (literal(s, &at, '+'))
            buf_char(clean, '+');
        else if (literal(s, &at, '-'))
            buf_char(clean, '-');
        if (!digit_run(s, &at, 10, clean)) return fail_at(p, start + at, 1, "invalid floating-point number");
    }
    if (at != s.len) return fail_at(p, start + at, 1, "invalid value");

    if (is_float) {
        double v;
        if (!str_to_f64(buf_view(clean), &v) || isinf(v))
            return fail_at(p, start, s.len, "invalid floating-point number");
        *out = (Json){.type = J_FLOAT, .f = v};
        return true;
    }
    uint64_t magnitude = 0, limit = negative ? (uint64_t)INT64_MAX + 1 : (uint64_t)INT64_MAX;
    for (size_t i = negative ? 1 : 0; i < clean->len; i++) {
        uint64_t d = (uint64_t)hex_value((unsigned char)clean->ptr[i]);
        if (magnitude > (limit - d) / (uint64_t)base) return fail_at(p, start, s.len, "number too large to fit");
        magnitude = magnitude * (uint64_t)base + d;
    }
    *out = (Json){.type = J_INT, .i = (int64_t)(negative ? 0 - magnitude : magnitude)};
    return true;
}

static bool is_token(int c) { return is_bare(c) || c == '+' || c == '.' || c == ':'; }

// Everything that is not a string, an array or an inline table.
static bool scalar(Parser *p, Json *out) {
    size_t start = p->pos;
    while (is_token(peek(p))) p->pos++;
    // A date and a time may be separated by a space.
    if (p->pos - start == 10 && p->src.ptr[start + 4] == '-' && peek(p) == ' ' && is_digit(peek_at(p, 1)) &&
        is_digit(peek_at(p, 2)) && peek_at(p, 3) == ':') {
        p->pos++;
        while (is_token(peek(p))) p->pos++;
    }
    Str s = str_sub(p->src, start, p->pos);
    if (s.len == 0) return FAIL_HERE(p, "invalid value");
    if (str_eq(s, S("true")) || str_eq(s, S("false"))) {
        *out = (Json){.type = J_BOOL, .b = s.ptr[0] == 't'};
        return true;
    }
    bool date = s.len >= 5 && is_digit(s.ptr[0]) && is_digit(s.ptr[1]) && is_digit(s.ptr[2]) && is_digit(s.ptr[3]) &&
                s.ptr[4] == '-';
    if (date || (s.len >= 3 && s.ptr[2] == ':')) {
        if (!date_time(s)) return fail_at(p, start, s.len, "invalid date-time");
        *out = (Json){.type = J_STR, .s = str_dup(p->a, s)};
        return true;
    }
    Buf clean = {};
    bool ok = number(p, s, start, &clean, out);
    buf_free(&clean);
    return ok;
}

// ---- values ---------------------------------------------------------------------------------------------------------

static bool parse_value(Parser *p, Json *out);

static bool parse_array(Parser *p, Json *out) {
    LIST(Json) items = {};
    p->pos++;
    for (;;) {
        if (!skip_blank(p)) return false;
        if (eat(p, ']')) break;
        Json v;
        if (!parse_value(p, &v)) return false;
        list_push(p->a, &items, v);
        if (!skip_blank(p)) return false;
        if (eat(p, ']')) break;
        if (!eat(p, ',')) return FAIL_HERE(p, "invalid array\nexpected `]`");
    }
    *out = (Json){.type = J_ARR};
    out->arr.items = items.items;
    out->arr.len = items.len;
    out->arr.cap = items.cap;
    return true;
}

// On one line, without a trailing comma.
static bool parse_inline_table(Parser *p, Json *out) {
    Node *table = new_node(p, N_TABLE);
    Key none = {};
    size_t open = p->pos++;
    skip_ws(p);
    if (!eat(p, '}')) {
        for (;;) {
            Key key = {};
            Json v;
            if (!parse_key(p, &key)) return false;
            if (!eat(p, '=')) return FAIL_HERE(p, "expected `.`, `=`");
            skip_ws(p);
            if (!parse_value(p, &v)) return false;
            if (!insert(p, table, &none, &key, v, open)) return false;
            skip_ws(p);
            if (eat(p, '}')) break;
            if (!eat(p, ',')) return FAIL_HERE(p, "invalid inline table\nexpected `}`");
        }
    }
    *out = to_json(p, table);
    return true;
}

static bool parse_value(Parser *p, Json *out) {
    int c = peek(p);
    if (c == '"' || c == '\'') {
        Str s;
        if (!parse_string(p, true, &s)) return false;
        *out = (Json){.type = J_STR, .s = s};
    } else if (c == '[' || c == '{') {
        if (++p->nest >= MAX_NEST) return FAIL_HERE(p, "recursion limit exceeded");
        if (!(c == '[' ? parse_array(p, out) : parse_inline_table(p, out))) return false;
        p->nest--;
    } else if (!scalar(p, out)) {
        return false;
    }
    out->end = (uint32_t)p->pos;
    return true;
}

// ---- the document ---------------------------------------------------------------------------------------------------

static bool document(Parser *p, Node *root) {
    Node *table = root;
    Key section = {};
    if (str_starts(p->src, S("\xEF\xBB\xBF"))) p->pos = 3;
    for (;;) {
        skip_ws(p);
        int c = peek(p);
        if (c < 0) return true;
        if (c == '#' || newline_len(p)) {
            if (!line_end(p)) return false;
            continue;
        }
        size_t at = p->pos;
        Key key = {};
        if (eat(p, '[')) {
            bool array = eat(p, '[');
            if (!parse_key(p, &key)) return false;
            Str close = array ? S("]]") : S("]");
            if (!str_starts(str_from_pos(p->src, p->pos), close))
                return FAIL_HERE(p, "invalid table header\nexpected `%.*s`", STR_ARG(close));
            p->pos += close.len;
            if (!line_end(p)) return false;
            table = open_table(p, root, &key, array, at);
            if (!table) return false;
            section = key;
        } else {
            Json v;
            if (!parse_key(p, &key)) return false;
            if (!eat(p, '=')) return FAIL_HERE(p, "expected `.`, `=`");
            skip_ws(p);
            if (!parse_value(p, &v)) return false;
            if (!line_end(p)) return false;
            if (!insert(p, table, &section, &key, v, at)) return false;
        }
    }
}

// The offset of the first byte that is not UTF-8.
static size_t invalid_utf8_at(Str s) {
    size_t pos = 0;
    while (pos < s.len) {
        size_t at = pos;
        if (utf8_next(s, &pos) == 0xFFFD && !(pos - at == 3 && memcmp(s.ptr + at, "\xEF\xBF\xBD", 3) == 0)) return at;
    }
    return s.len;
}

bool toml_parse(Arena *a, Str text, Json *out, Err *err) {
    Parser p = {.a = a, .src = text.ptr ? text : S(""), .err = err};
    if (text.len >= UINT32_MAX) return fail_at(&p, 0, 1, "the document is too large");
    if (!utf8_valid(p.src)) return fail_at(&p, invalid_utf8_at(p.src), 1, "invalid utf-8 sequence");
    Node *root = new_node(&p, N_TABLE);
    if (!document(&p, root)) return false;
    *out = to_json(&p, root);
    out->end = (uint32_t)text.len;
    return true;
}
