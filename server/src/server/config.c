// server.toml. Every field has a default, so a missing file at the default path means "all defaults". The refusals and
// their texts are what the Rust server gave (tests/golden/server/transcripts/config_*.json).
#include "base/text.h"
#include "server/server.h"

#include <arpa/inet.h>
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <unistd.h>

enum { MAX_PARALLEL_RUNS = 16, MAX_MODEL_NAME = 60, SEP = 0x1F };

// ---- where an error is ----------------------------------------------------------------------------------------------
// The TOML tree has no positions. A file that was refused is scanned once more for the span of one key path. The
// document is known to be valid TOML by then, so the scan only has to find where things begin and end.

typedef struct Span {
    size_t at, len;
} Span;
typedef struct Located {
    Str path; // keys and array indices joined by SEP
    Span key, value;
} Located;
typedef struct Scan {
    Arena *a;
    Str src;
    size_t pos;
    LIST(Located) found;
    StrList arrays; // one entry for every [[header]] seen, by its path
} Scan;

static int scan_peek(const Scan *s) { return s->pos < s->src.len ? (unsigned char)s->src.ptr[s->pos] : -1; }

static void scan_blank(Scan *s) { // white space, newlines and comments
    for (int c; (c = scan_peek(s)) >= 0;) {
        if (c == '#') {
            while ((c = scan_peek(s)) >= 0 && c != '\n') s->pos++;
        } else if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
            s->pos++;
        } else {
            return;
        }
    }
}

static void scan_string(Scan *s) {
    char quote = s->src.ptr[s->pos];
    Str three = quote == '"' ? S("\"\"\"") : S("'''");
    bool multiline = str_starts(str_from_pos(s->src, s->pos), three);
    s->pos += multiline ? 3 : 1;
    while (s->pos < s->src.len) {
        if (quote == '"' && s->src.ptr[s->pos] == '\\') {
            s->pos += 2;
        } else if (multiline && str_starts(str_from_pos(s->src, s->pos), three)) {
            s->pos += 3;
            while (scan_peek(s) == quote) s->pos++; // up to two quotes may belong to the text
            return;
        } else if (!multiline && s->src.ptr[s->pos] == quote) {
            s->pos++;
            return;
        } else {
            s->pos++;
        }
    }
    s->pos = s->src.len;
}

static Str scan_join(Scan *s, Str path, Str part) {
    return path.len ? str_fmt(s->a, "%.*s%c%.*s", STR_ARG(path), SEP, STR_ARG(part)) : part;
}

// One segment of a key, decoded.
static Str scan_segment(Scan *s, Span *span) {
    while (scan_peek(s) == ' ' || scan_peek(s) == '\t') s->pos++;
    size_t at = s->pos;
    int c = scan_peek(s);
    if (c == '"' || c == '\'') {
        scan_string(s);
        *span = (Span){at, s->pos - at};
        Json doc;
        Str line = str_fmt(s->a, "k=%.*s", (int)span->len, s->src.ptr + at);
        return toml_parse(s->a, line, &doc, nullptr) ? json_str(json_get(&doc, "k")) : S("");
    }
    while ((c = scan_peek(s)) >= 0 && c != '.' && c != '=' && c != ']' && c != ' ' && c != '\t') s->pos++;
    *span = (Span){at, s->pos - at};
    return str_sub(s->src, at, s->pos);
}

static void scan_value(Scan *s, Str path);

static void scan_found(Scan *s, Str path, Span key, Span value) {
    list_push(s->a, &s->found, (Located){path, key, value});
}

// `a.b.c = value`, after which the position is behind the value.
static void scan_pair(Scan *s, Str prefix) {
    Str path = prefix;
    Span key = {};
    size_t at = s->pos;
    for (;;) {
        Str part = scan_segment(s, &key);
        path = scan_join(s, path, part);
        while (scan_peek(s) == ' ' || scan_peek(s) == '\t') s->pos++;
        if (scan_peek(s) != '.') break;
        s->pos++;
        scan_found(s, path, key, (Span){at, 0});
    }
    if (scan_peek(s) == '=') s->pos++;
    while (scan_peek(s) == ' ' || scan_peek(s) == '\t') s->pos++;
    size_t value = s->pos;
    scan_value(s, path);
    scan_found(s, path, key, (Span){value, s->pos - value});
}

static void scan_value(Scan *s, Str path) {
    int c = scan_peek(s);
    if (c == '"' || c == '\'') {
        scan_string(s);
    } else if (c == '[') {
        s->pos++;
        for (size_t i = 0;; i++) {
            scan_blank(s);
            if (scan_peek(s) == ']' || scan_peek(s) < 0) break;
            Str item = scan_join(s, path, str_fmt(s->a, "%zu", i));
            size_t at = s->pos;
            scan_value(s, item);
            scan_found(s, item, (Span){at, s->pos - at}, (Span){at, s->pos - at});
            scan_blank(s);
            if (scan_peek(s) == ',') s->pos++;
            if (s->pos == at) break;
        }
        s->pos++;
    } else if (c == '{') {
        s->pos++;
        for (;;) {
            scan_blank(s);
            if (scan_peek(s) == '}' || scan_peek(s) < 0) break;
            size_t at = s->pos;
            scan_pair(s, path);
            scan_blank(s);
            if (scan_peek(s) == ',') s->pos++;
            if (s->pos == at) break;
        }
        s->pos++;
    } else { // a number, a boolean or a date (which may hold one space)
        size_t end = s->pos;
        while ((c = scan_peek(s)) >= 0 && c != ',' && c != ']' && c != '}' && c != '#' && c != '\n' && c != '\r') {
            s->pos++;
            if (c != ' ' && c != '\t') end = s->pos;
        }
        s->pos = end;
    }
}

static size_t scan_count(const Scan *s, Str path) {
    size_t n = 0;
    list_for(Str, p, &s->arrays) n += str_eq(*p, path);
    return n;
}

static Str scan_header(Scan *s) {
    size_t at = s->pos++;
    bool array = scan_peek(s) == '[';
    if (array) s->pos++;
    Str paths[82];
    Span keys[82];
    size_t n = 0;
    Str path = S("");
    while (n < COUNT_OF(paths)) {
        path = scan_join(s, path, scan_segment(s, &keys[n]));
        while (scan_peek(s) == ' ' || scan_peek(s) == '\t') s->pos++;
        bool more = scan_peek(s) == '.';
        paths[n] = path;
        // A header through an array of tables means its latest table.
        size_t tables = scan_count(s, path);
        if (more && tables) path = scan_join(s, path, str_fmt(s->a, "%zu", tables - 1));
        n++;
        if (!more) break;
        s->pos++;
    }
    while (scan_peek(s) == ']') s->pos++;
    Span header = {at, s->pos - at};
    for (size_t i = 0; i < n; i++) scan_found(s, paths[i], keys[i], header);
    if (!array || n == 0) return path;
    Str item = scan_join(s, path, str_fmt(s->a, "%zu", scan_count(s, path)));
    list_push(s->a, &s->arrays, path);
    scan_found(s, item, keys[n - 1], header);
    return item;
}

static bool locate(Arena *a, Str text, Str path, Located *out) {
    Scan s = {.a = a, .src = text};
    if (str_starts(text, S("\xEF\xBB\xBF"))) s.pos = 3;
    Str section = S("");
    for (;;) {
        scan_blank(&s);
        if (scan_peek(&s) < 0) break;
        size_t at = s.pos;
        if (scan_peek(&s) == '[')
            section = scan_header(&s);
        else
            scan_pair(&s, section);
        if (s.pos == at) break;
    }
    list_for(Located, f, &s.found) {
        if (str_eq(f->path, path)) {
            *out = *f;
            return true;
        }
    }
    return false;
}

// ---- errors ---------------------------------------------------------------------------------------------------------

typedef struct Cfg {
    Arena *a;
    Str text;
    Err *err;
} Cfg;

// The message in the shape of the `toml` crate: the line, a caret under the span, what is wrong.
static Str snippet(Arena *a, Str text, Span span, Str what) {
    const char *s = text.ptr;
    size_t at = MIN(span.at, text.len ? text.len - 1 : 0);
    size_t line = 1, start = 0;
    for (size_t i = 0; i < at; i++)
        if (s[i] == '\n') line++, start = i + 1;
    size_t column = 0;
    for (size_t i = start; i < at; i++)
        if (((unsigned char)s[i] & 0xC0U) != 0x80U) column++;
    size_t end = start;
    while (end < text.len && s[end] != '\n') end++;
    Str content = str_sub(text, start, end);
    if (content.len && content.ptr[content.len - 1] == '\r') content.len--;

    Buf b = {};
    int gutter = snprintf(nullptr, 0, "%zu", line);
    buf_fmt(&b, "TOML parse error at line %zu, column %zu\n%*s|\n%zu | ", line, column + 1, gutter + 1, "", line);
    buf_str(&b, content);
    buf_fmt(&b, "\n%*s|", gutter + 1, "");
    for (size_t i = 0; i <= column; i++) buf_char(&b, ' ');
    size_t rest = content.len > column ? content.len - column : 0;
    for (size_t i = 0; i < MAX(MIN(span.len, rest), 1); i++) buf_char(&b, '^');
    buf_char(&b, '\n');
    buf_str(&b, what);
    buf_char(&b, '\n');
    return buf_take(&b, a);
}

typedef enum At { AT_VALUE, AT_KEY } At;

static bool refuse(Cfg *c, Str path, At where, Str what) {
    Located at;
    Str msg = what;
    if (locate(c->a, c->text, path, &at)) msg = snippet(c->a, c->text, where == AT_KEY ? at.key : at.value, what);
    if (c->err) *c->err = (Err){0, msg};
    return false;
}

// Text as Rust's `{:?}` writes a string.
static Str quoted(Arena *a, Str s) {
    Buf b = {};
    buf_char(&b, '"');
    for (size_t pos = 0; pos < s.len;) {
        size_t at = pos;
        uint32_t cp = utf8_next(s, &pos);
        switch (cp) {
        case '"': buf_str(&b, S("\\\"")); break;
        case '\\': buf_str(&b, S("\\\\")); break;
        case '\n': buf_str(&b, S("\\n")); break;
        case '\r': buf_str(&b, S("\\r")); break;
        case '\t': buf_str(&b, S("\\t")); break;
        case 0: buf_str(&b, S("\\0")); break;
        default:
            if (cp < 0x20 || (cp >= 0x7F && cp < 0xA0) || cp == 0xFEFF || (cp >= 0x2028 && cp <= 0x202E))
                buf_fmt(&b, "\\u{%x}", (unsigned)cp);
            else
                buf_add(&b, s.ptr + at, pos - at);
        }
    }
    buf_char(&b, '"');
    return buf_take(&b, a);
}

static Str unexpected(Arena *a, const Json *v) {
    switch (v->type) {
    case J_BOOL: return str_fmt(a, "boolean `%s`", v->b ? "true" : "false");
    case J_INT: return str_fmt(a, "integer `%lld`", (long long)v->i);
    case J_UINT: return str_fmt(a, "integer `%llu`", (unsigned long long)v->u);
    case J_FLOAT: {
        Buf b = {};
        buf_f64(&b, v->f);
        if (isfinite(v->f) && str_find_char(buf_view(&b), '.') < 0) buf_str(&b, S(".0"));
        Str n = buf_take(&b, a);
        return str_fmt(a, "floating point `%.*s`", STR_ARG(n));
    }
    case J_STR: {
        Str q = quoted(a, v->s);
        return str_fmt(a, "string %.*s", STR_ARG(q));
    }
    case J_ARR: return S("sequence");
    case J_OBJ: return S("map");
    default: return S("unit value");
    }
}

static bool wrong_type(Cfg *c, Str path, const Json *v, const char *expected) {
    Str found = unexpected(c->a, v);
    return refuse(c, path, AT_VALUE, str_fmt(c->a, "invalid type: %.*s, expected %s", STR_ARG(found), expected));
}

// "`a`", "`a` or `b`", "one of `a`, `b`, `c`".
static Str choices(Arena *a, const char *const *names, size_t count) {
    Buf b = {};
    if (count > 2) buf_str(&b, S("one of "));
    for (size_t i = 0; i < count; i++) buf_fmt(&b, "%s`%s`", i == 0 ? "" : count == 2 ? " or " : ", ", names[i]);
    return buf_take(&b, a);
}

// ---- reading values -------------------------------------------------------------------------------------------------

static Str child(Cfg *c, Str path, Str name) {
    return path.len ? str_fmt(c->a, "%.*s%c%.*s", STR_ARG(path), SEP, STR_ARG(name)) : name;
}
static Str element(Cfg *c, Str path, size_t i) { return child(c, path, str_fmt(c->a, "%zu", i)); }

static bool read_bool(Cfg *c, Str path, const Json *v, bool *out) {
    if (v->type != J_BOOL) return wrong_type(c, path, v, "a boolean");
    *out = v->b;
    return true;
}

static bool read_str(Cfg *c, Str path, const Json *v, const char *expected, Str *out) {
    if (v->type != J_STR) return wrong_type(c, path, v, expected);
    *out = v->s;
    return true;
}

static bool read_path(Cfg *c, Str path, const Json *v, Str *out) { return read_str(c, path, v, "path string", out); }

static bool read_uint(Cfg *c, Str path, const Json *v, uint64_t max, const char *type, uint64_t *out) {
    if (v->type != J_INT && v->type != J_UINT) return wrong_type(c, path, v, type);
    bool negative = v->type == J_INT && v->i < 0;
    uint64_t n = v->type == J_INT ? (uint64_t)v->i : v->u;
    if (negative || n > max) {
        Str found = unexpected(c->a, v);
        return refuse(c, path, AT_VALUE, str_fmt(c->a, "invalid value: %.*s, expected %s", STR_ARG(found), type));
    }
    *out = n;
    return true;
}

static bool read_strings(Cfg *c, Str path, const Json *v, bool paths, StrList *out) {
    if (v->type != J_ARR) return wrong_type(c, path, v, "a sequence");
    *out = (StrList){};
    for (size_t i = 0; i < v->arr.len; i++) {
        Str s;
        if (!read_str(c, element(c, path, i), &v->arr.items[i], paths ? "path string" : "a string", &s)) return false;
        list_push(c->a, out, s);
    }
    return true;
}

// One struct of the file: which keys it has, and how each is read.
typedef bool (*FieldFn)(Cfg *c, Str path, const Json *v, size_t field, void *out);

static bool read_table(Cfg *c, Str path, const Json *v, const char *type, const char *const *names, size_t count,
                       FieldFn field, void *out) {
    if (v->type != J_OBJ) return wrong_type(c, path, v, str_c(c->a, str_fmt(c->a, "struct %s", type)));
    for (size_t i = 0; i < v->obj.len; i++) {
        Str key = v->obj.fields[i].key;
        Str at = child(c, path, key);
        size_t n = 0;
        while (n < count && !str_eq(key, str_from(names[n]))) n++;
        if (n == count) {
            Str list = choices(c->a, names, count);
            return refuse(c, at, AT_KEY,
                          str_fmt(c->a, "unknown field `%.*s`, expected %.*s", STR_ARG(key), STR_ARG(list)));
        }
        if (!field(c, at, &v->obj.fields[i].value, n, out)) return false;
    }
    return true;
}

static bool missing(Cfg *c, Str path, const Json *v, const char *name) {
    if (json_get(v, name)) return true;
    return refuse(c, path, AT_VALUE, str_fmt(c->a, "missing field `%s`", name));
}

// ---- the sections ---------------------------------------------------------------------------------------------------

static bool read_variant(Cfg *c, Str path, const Json *v, const char *const *names, size_t count, size_t *out) {
    if (v->type != J_STR) return refuse(c, path, AT_VALUE, S("wanted string or table"));
    for (size_t i = 0; i < count; i++) {
        if (str_eq(v->s, str_from(names[i]))) {
            *out = i;
            return true;
        }
    }
    Str list = choices(c->a, names, count);
    return refuse(c, path, AT_VALUE,
                  str_fmt(c->a, "unknown variant `%.*s`, expected %.*s", STR_ARG(v->s), STR_ARG(list)));
}

static bool permissions_field(Cfg *c, Str path, const Json *v, size_t field, void *out) {
    Permissions *p = out;
    if (field == 0) {
        static const PermissionMode modes[] = {MODE_ASK, MODE_DESIGN, MODE_PLAN};
        const char *names[COUNT_OF(modes)];
        for (size_t i = 0; i < COUNT_OF(modes); i++) names[i] = mode_name(modes[i]);
        size_t n;
        if (!read_variant(c, path, v, names, COUNT_OF(modes), &n)) return false;
        p->mode = modes[n];
        return true;
    }
    if (v->type != J_ARR) return wrong_type(c, path, v, "a sequence");
    const char *names[CAP_COUNT];
    for (int i = 0; i < CAP_COUNT; i++) names[i] = capability_name((Capability)i);
    for (size_t i = 0; i < v->arr.len; i++) {
        size_t n;
        if (!read_variant(c, element(c, path, i), &v->arr.items[i], names, CAP_COUNT, &n)) return false;
        p->extra |= 1U << n;
    }
    return true;
}

static bool device_field(Cfg *c, Str path, const Json *v, size_t field, void *out) {
    DeviceConfig *d = out;
    Str s = STR_NONE;
    switch (field) {
    case 0:
        if (!read_str(c, path, v, "a string", &s)) return false;
        d->id = s;
        return true;
    case 1: return read_str(c, path, v, "a string", &d->name);
    case 2: return read_str(c, path, v, "a string", &d->driver);
    default: d->config = *v; return true;
    }
}

static bool read_env(Cfg *c, Str path, const Json *v, StrMap *out) {
    if (v->type != J_OBJ) return wrong_type(c, path, v, "a map");
    for (size_t i = 0; i < v->obj.len; i++) {
        Str key = v->obj.fields[i].key, value;
        if (!read_str(c, child(c, path, key), &v->obj.fields[i].value, "a string", &value)) return false;
        strmap_set(c->a, out, key, value);
    }
    return true;
}

static bool plugin_field(Cfg *c, Str path, const Json *v, size_t field, void *out) {
    PluginConfig *p = out;
    uint64_t n = 0;
    switch (field) {
    case 0: return read_str(c, path, v, "a string", &p->id);
    case 1: return read_strings(c, path, v, false, &p->command);
    case 2: return read_env(c, path, v, &p->env);
    case 3: return read_path(c, path, v, &p->working_dir);
    case 4: return read_uint(c, path, v, UINT64_MAX, "u64", &p->call_timeout_ms);
    case 5: return read_uint(c, path, v, UINT64_MAX, "u64", &p->upload_timeout_ms);
    case 6: return read_uint(c, path, v, UINT64_MAX, "u64", &p->restart_backoff_ms);
    case 7: return read_uint(c, path, v, UINT64_MAX, "u64", &p->restart_backoff_max_ms);
    default:
        if (!read_uint(c, path, v, SIZE_MAX, "usize", &n)) return false;
        p->inline_upload_max_bytes = (size_t)n;
        return true;
    }
}

static bool slicer_field(Cfg *c, Str path, const Json *v, size_t field, void *out) {
    return read_path(c, path, v, &((Config *)out)->orca_path);
}

static bool cad_field(Cfg *c, Str path, const Json *v, size_t field, void *out) {
    Str ignored; // python and script: from before the CAD worker was a program
    return read_path(c, path, v, field == 0 ? &((Config *)out)->cad_program : &ignored);
}

static bool notify_field(Cfg *c, Str path, const Json *v, size_t field, void *out) {
    Config *cfg = out;
    if (field == 0) {
        cfg->notify_desktop.has = true;
        return read_bool(c, path, v, &cfg->notify_desktop.v);
    }
    if (field == 1) return read_path(c, path, v, &cfg->notify_send);
    return true; // t3_cli: set by older configs, accepted and ignored
}

static bool sims_field(Cfg *c, Str path, const Json *v, size_t field, void *out) {
    Config *cfg = out;
    if (field == 0) return read_path(c, path, v, &cfg->sims_dir);
    uint64_t n;
    if (!read_uint(c, path, v, SIZE_MAX, "usize", &n)) return false;
    cfg->max_parallel_runs = (size_t)n;
    return true;
}

static bool print_log_field(Cfg *c, Str path, const Json *v, size_t field, void *out) {
    PrintLogConfig *p = out;
    uint64_t n;
    switch (field) {
    case 0: return read_bool(c, path, v, &p->enabled);
    case 1: return read_path(c, path, v, &p->folder);
    case 2: return read_bool(c, path, v, &p->photos);
    case 3:
        if (!read_uint(c, path, v, UINT32_MAX, "u32", &n)) return false;
        p->photo_every_s = (uint32_t)n;
        return true;
    case 4: return read_bool(c, path, v, &p->show_photos_to_agent);
    case 5: return read_bool(c, path, v, &p->agent_summary);
    default: return read_str(c, path, v, "a string", &p->summary_model);
    }
}

#define TABLE(c, path, v, type, names, fn, out) read_table(c, path, v, type, names, COUNT_OF(names), fn, out)

static bool read_devices(Cfg *c, Str path, const Json *v, DeviceConfigList *out) {
    static const char *const names[] = {"id", "name", "driver", "config"};
    if (v->type != J_ARR) return wrong_type(c, path, v, "a sequence");
    for (size_t i = 0; i < v->arr.len; i++) {
        Str at = element(c, path, i);
        const Json *item = &v->arr.items[i];
        DeviceConfig d = {.name = STR_NONE, .config = json_null()};
        if (!TABLE(c, at, item, "DeviceConfig", names, device_field, &d)) return false;
        if (!missing(c, at, item, "id") || !missing(c, at, item, "driver")) return false;
        list_push(c->a, out, d);
    }
    return true;
}

static bool config_field(Cfg *c, Str path, const Json *v, size_t field, void *out) {
    static const char *const permissions[] = {"mode", "extra"};
    static const char *const plugin[] = {"id",
                                         "command",
                                         "env",
                                         "working_dir",
                                         "call_timeout_ms",
                                         "upload_timeout_ms",
                                         "restart_backoff_ms",
                                         "restart_backoff_max_ms",
                                         "inline_upload_max_bytes"};
    static const char *const slicer[] = {"orca_path"};
    static const char *const cad[] = {"program", "python", "script"};
    static const char *const notify[] = {"desktop", "notify_send", "t3_cli"};
    static const char *const sims[] = {"dir", "max_parallel_runs"};
    static const char *const print_log[] = {
        "enabled", "folder", "photos", "photo_every_s", "show_photos_to_agent", "agent_summary", "summary_model"};
    Config *cfg = out;
    switch (field) {
    case 0: {
        if (v->type != J_STR) return wrong_type(c, path, v, "socket address");
        cfg->listen = v->s;
        // Checked here, so that the refusal names the line.
        Str ip;
        uint16_t port;
        unsigned char raw[16];
        int family;
        Str text = v->s;
        ptrdiff_t colon = str_rfind_char(text, ':');
        bool ok = colon > 0;
        uint64_t number = 0;
        if (ok) {
            Str digits = str_from_pos(text, (size_t)colon + 1);
            ok = digits.len > 0 && digits.ptr[0] != '+' && str_to_u64(digits, &number) && number <= UINT16_MAX;
        }
        port = (uint16_t)number;
        ip = ok ? str_sub(text, 0, (size_t)colon) : S("");
        bool v6 = ip.len >= 2 && ip.ptr[0] == '[' && ip.ptr[ip.len - 1] == ']';
        Str scope = S("");
        if (v6) {
            ip = str_sub(ip, 1, ip.len - 1);
            ptrdiff_t percent = str_find_char(ip, '%');
            if (percent >= 0) {
                scope = str_from_pos(ip, (size_t)percent);
                uint64_t id;
                ok = ok && scope.len > 1 && str_to_u64(str_from_pos(scope, 1), &id) && id <= UINT32_MAX;
                ip = str_sub(ip, 0, (size_t)percent);
            }
        }
        family = v6 ? AF_INET6 : AF_INET;
        ok = ok && str_find_char(ip, '\0') < 0 && inet_pton(family, str_c(c->a, ip), raw) == 1;
        if (!ok) return refuse(c, path, AT_VALUE, S("invalid socket address syntax"));
        char shown[INET6_ADDRSTRLEN];
        inet_ntop(family, raw, shown, sizeof shown);
        // macOS reads 127.0.0.010 too, where others would take the 010 for 8.
        if (!v6 && !str_eq(ip, str_from(shown))) return refuse(c, path, AT_VALUE, S("invalid socket address syntax"));
        cfg->listen_ip = str_fmt(c->a, "%s%.*s", shown, STR_ARG(scope));
        cfg->listen_port = port;
        cfg->listen = str_fmt(c->a, v6 ? "[%.*s]:%u" : "%.*s:%u", STR_ARG(cfg->listen_ip), port);
        return true;
    }
    case 1: return read_bool(c, path, v, &cfg->tailscale);
    case 2: return read_path(c, path, v, &cfg->data_dir);
    case 3: return read_strings(c, path, v, true, &cfg->roots);
    case 4: return TABLE(c, path, v, "PermissionsConfig", permissions, permissions_field, &cfg->permissions);
    case 5: return read_devices(c, path, v, &cfg->devices);
    case 6: {
        if (v->type != J_ARR) return wrong_type(c, path, v, "a sequence");
        for (size_t i = 0; i < v->arr.len; i++) {
            Str at = element(c, path, i);
            const Json *item = &v->arr.items[i];
            PluginConfig p = plugin_config_default();
            p.working_dir = STR_NONE;
            if (!TABLE(c, at, item, "PluginConfig", plugin, plugin_field, &p)) return false;
            if (!missing(c, at, item, "id") || !missing(c, at, item, "command")) return false;
            list_push(c->a, &cfg->plugins, p);
        }
        return true;
    }
    case 7: return TABLE(c, path, v, "SlicerConfig", slicer, slicer_field, cfg);
    case 8: return TABLE(c, path, v, "CadSection", cad, cad_field, cfg);
    case 9: return TABLE(c, path, v, "NotifySection", notify, notify_field, cfg);
    case 10: return TABLE(c, path, v, "SimsSection", sims, sims_field, cfg);
    default: return TABLE(c, path, v, "PrintLogSection", print_log, print_log_field, &cfg->print_log);
    }
}

// ---- the whole file -------------------------------------------------------------------------------------------------

static Str home(Arena *a) {
#ifdef _WIN32
    return home_dir(a);
#else
    Str dir = env_get("HOME");
    return dir.len ? dir : S("/");
#endif
}

// `~` and `~/x` become paths under the home folder, as the Rust server wrote them: `~` alone keeps a trailing slash.
// Windows's own way to write a path is fine too.
static Str tilde(Arena *a, Str path) {
    if (!str_is_some(path)) return path;
    path = path_from_outside(a, path);
    if (!str_eq(path, S("~")) && !str_starts(path, S("~/"))) return path;
    Str dir = home(a);
    Str rest = str_from_pos(path, 1);
    while (rest.len && rest.ptr[0] == '/') rest = str_from_pos(rest, 1);
    const char *slash = dir.ptr[dir.len - 1] == '/' ? "" : "/";
    return str_fmt(a, "%.*s%s%.*s", STR_ARG(dir), slash, STR_ARG(rest));
}

static Config defaults(Arena *a) {
    Config c = {
        .listen = S("127.0.0.1:7878"),
        .listen_ip = S("127.0.0.1"),
        .listen_port = 7878,
        .data_dir = S("~/.local/share/physical-tools"),
        .permissions = {.mode = MODE_PLAN},
        .orca_path = STR_NONE,
        .cad_program = STR_NONE,
        .notify_send = STR_NONE,
        .sims_dir = STR_NONE,
        .max_parallel_runs = 2,
        .print_log = {.folder = STR_NONE, .photo_every_s = 10, .summary_model = S("haiku")},
    };
    list_push(a, &c.roots, S("~/Repos"));
    // Where T3 Code keeps the threads that belong to no project.
    Str scratch = S("~/.t3/scratch");
    if (dir_exists(tilde(a, scratch))) list_push(a, &c.roots, scratch);
    return c;
}

static void expand(Arena *a, Config *c) {
    c->data_dir = tilde(a, c->data_dir);
    c->notify_send = tilde(a, c->notify_send);
    c->sims_dir = tilde(a, c->sims_dir);
    c->print_log.folder = tilde(a, c->print_log.folder);
    c->orca_path = tilde(a, c->orca_path);
    c->cad_program = tilde(a, c->cad_program);
    list_for(DeviceConfig, d, &c->devices) {
        Str file = json_str(json_get(&d->config, "access_code_file"));
        if (str_is_some(file)) json_set(a, &d->config, "access_code_file", json_from_str(tilde(a, file)));
    }
    list_for(PluginConfig, p, &c->plugins) {
        p->working_dir = tilde(a, p->working_dir);
        if (p->command.len) p->command.items[0] = tilde(a, p->command.items[0]);
    }
}

static bool valid_model_name(Str name) {
    if (name.len < 1 || name.len > MAX_MODEL_NAME) return false;
    for (size_t i = 0; i < name.len; i++) {
        char ch = name.ptr[i];
        bool plain = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9');
        if (!plain && (ch == '\0' || !strchr("-_.:/[]@", ch))) return false;
    }
    return true;
}

// An address that takes connections from every network. `::ffff:0.0.0.0` does so for IPv4; the Rust server let it in.
static bool every_network(Str ip) {
    ptrdiff_t scope = str_find_char(ip, '%');
    char text[INET6_ADDRSTRLEN] = {};
    memcpy(text, ip.ptr, MIN(scope < 0 ? ip.len : (size_t)scope, sizeof text - 1));
    static const unsigned char zero[16], mapped[12] = {[10] = 0xff, [11] = 0xff};
    unsigned char raw[16];
    if (inet_pton(AF_INET, text, raw) == 1) return memcmp(raw, zero, 4) == 0;
    if (inet_pton(AF_INET6, text, raw) != 1) return true; // it was read before, so this does not happen
    return memcmp(raw, zero, 16) == 0 || (memcmp(raw, mapped, 12) == 0 && memcmp(raw + 12, zero, 4) == 0);
}

#define REFUSE(...) return fail(a, err, 0, __VA_ARGS__)

static bool validate(Arena *a, const Config *c, Err *err) {
    if (every_network(c->listen_ip))
        REFUSE("listen = \"%.*s\" would accept connections from every network. The server trusts the tailnet instead "
               "of tokens, so it only binds specific addresses: keep 127.0.0.1 and set tailscale = true",
               STR_ARG(c->listen));
    if (!path_is_absolute(c->data_dir))
        REFUSE("data_dir must be an absolute path (or start with ~/), got %.*s", STR_ARG(c->data_dir));
    Str folder = c->print_log.folder;
    if (str_is_some(folder) && !path_is_absolute(folder))
        REFUSE("[print_log] folder must be an absolute path (or start with ~/), got %.*s", STR_ARG(folder));
    if (!valid_model_name(c->print_log.summary_model)) {
        Str got = quoted(a, c->print_log.summary_model);
        REFUSE("[print_log] summary_model must be a model name of at most 60 letters, digits and - _ . : / [ ] @, "
               "e.g. \"haiku\", got %.*s",
               STR_ARG(got));
    }
    if (str_is_some(c->sims_dir) && !path_is_absolute(c->sims_dir))
        REFUSE("[sims] dir must be an absolute path (or start with ~/), got %.*s", STR_ARG(c->sims_dir));
    if (c->max_parallel_runs < 1 || c->max_parallel_runs > MAX_PARALLEL_RUNS)
        REFUSE("[sims] max_parallel_runs must be between 1 and %d, got %zu", MAX_PARALLEL_RUNS, c->max_parallel_runs);
    Index *ids = index_new(a, c->devices.len);
    list_for(DeviceConfig, d, &c->devices) {
        if (!str_trim(d->id).len) REFUSE("a [[devices]] entry has an empty id");
        if (!str_trim(d->driver).len) REFUSE("device %.*s has an empty driver", STR_ARG(d->id));
        if (!index_put(ids, d->id, 0)) REFUSE("device id %.*s is used twice", STR_ARG(d->id));
        if (d->config.type != J_NULL && d->config.type != J_OBJ)
            REFUSE("device %.*s: config must be a table", STR_ARG(d->id));
    }
    Index *plugins = index_new(a, c->plugins.len);
    list_for(PluginConfig, p, &c->plugins) {
        if (!str_trim(p->id).len) REFUSE("a [[plugins]] entry has an empty id");
        if (!p->command.len || !str_trim(p->command.items[0]).len)
            REFUSE("plugin %.*s has an empty command", STR_ARG(p->id));
        if (!index_put(plugins, p->id, 0)) REFUSE("plugin id %.*s is used twice", STR_ARG(p->id));
    }
    return true;
}

bool config_parse(Arena *a, Str text, Config *out, Err *err) {
    static const char *const names[] = {"listen",  "tailscale", "data_dir", "roots",  "permissions", "devices",
                                        "plugins", "slicer",    "cad",      "notify", "sims",        "print_log"};
    Json doc;
    if (!toml_parse(a, text, &doc, err)) return false;
    Cfg c = {a, text, err};
    *out = defaults(a);
    if (!TABLE(&c, S(""), &doc, "Config", names, config_field, out)) return false;
    expand(a, out);
    return validate(a, out, err);
}

Str config_folder(Arena *a) {
    Str base = env_get("XDG_CONFIG_HOME");
    return base.len ? path_from_outside(a, base) : path_join(a, home(a), S(".config"));
}

bool config_load(Arena *a, Str flag, LoadedConfig *out, Err *err) {
    Str env = env_get("PHYSICAL_CONFIG");
    bool explicit = true;
    Str path;
    if (str_is_some(flag)) {
        path = tilde(a, flag);
    } else if (env.len) {
        path = tilde(a, env);
    } else {
        path = path_join(a, config_folder(a), S("physical-tools/server.toml"));
        explicit = false;
    }
    *out = (LoadedConfig){.path = path};
    Str text;
    Err cause = {};
    if (!file_read(a, path, SIZE_MAX, &text, &cause)) {
        if (cause.kind == ENOENT && !explicit) {
            out->config = defaults(a);
            expand(a, &out->config);
            return validate(a, &out->config, err);
        }
        Str why = os_error(a, cause.kind);
        return fail(a, err, 0, "cannot read config %.*s: %.*s", STR_ARG(path), STR_ARG(why));
    }
    if (!utf8_valid(text))
        return fail(a, err, 0, "cannot read config %.*s: stream did not contain valid UTF-8", STR_ARG(path));
    Err why = {};
    if (!config_parse(a, text, &out->config, &why))
        return fail(a, err, 0, "invalid config %.*s: %.*s", STR_ARG(path), STR_ARG(why.msg));
    out->from_file = true;
    return true;
}

void config_roots(Arena *a, const Config *c, StrList *out) {
    list_for(Str, r, &c->roots) list_push(a, out, tilde(a, *r));
}

bool config_notifies(const Config *c) { return !c->notify_desktop.has || c->notify_desktop.v; }

Str config_cad_program(Arena *a, const Config *c) {
    if (str_is_some(c->cad_program)) return c->cad_program;
    return path_join(a, path_dir(self_exe(a)), S("physical-cad" EXE));
}

Str config_print_log_file(Arena *a, const Config *c) { return path_join(a, c->data_dir, S("print-log.jsonl")); }

Str config_print_log_folder(Arena *a, const Config *c) {
    return str_is_some(c->print_log.folder) ? c->print_log.folder : path_join(a, c->data_dir, S("print-log"));
}

Str config_sims_dir(Arena *a, const Config *c) {
    return str_is_some(c->sims_dir) ? c->sims_dir : path_join(a, c->data_dir, S("sims"));
}

bool config_takes_photos(const Config *c) { return c->print_log.enabled && c->print_log.photos; }

bool config_shows_photos(const Config *c) { return config_takes_photos(c) && c->print_log.show_photos_to_agent; }

Str config_summary_model(const Config *c) {
    return c->print_log.enabled && c->print_log.agent_summary ? c->print_log.summary_model : STR_NONE;
}
