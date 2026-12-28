// URLs, percent-encoding and HTTP header lists.
#include "net/internal.h"

int http_hex_digit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}

static bool unreserved(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || (c && strchr("-._~", c));
}

static void add_escape(Buf *b, char c) { buf_fmt(b, "%%%02X", (unsigned char)c); }

// Strict: STR_NONE at a `%` without two hex digits. Lenient: keeps it.
static Str decode(Arena *a, Str s, bool plus_is_space, bool strict) {
    char *out = arena_alloc(a, s.len + 1);
    size_t n = 0;
    for (size_t i = 0; i < s.len; i++) {
        char c = s.ptr[i];
        int hi = c == '%' && i + 2 < s.len ? http_hex_digit(s.ptr[i + 1]) : -1;
        int lo = hi >= 0 ? http_hex_digit(s.ptr[i + 2]) : -1;
        if (lo >= 0) {
            c = (char)(hi * 16 + lo);
            i += 2;
        } else if (c == '%' && strict) {
            return STR_NONE;
        } else if (c == '+' && plus_is_space) {
            c = ' ';
        }
        out[n++] = c;
    }
    return (Str){out, n};
}

Str url_decode(Arena *a, Str s, bool plus_is_space) {
    Str decoded = decode(a, s, plus_is_space, true);
    return str_is_some(decoded) && utf8_valid(decoded) ? decoded : STR_NONE;
}

Str http_decode_lenient(Arena *a, Str s, bool plus_is_space) { return decode(a, s, plus_is_space, false); }

Str url_encode(Arena *a, Str s) {
    Buf b = {};
    for (size_t i = 0; i < s.len; i++) {
        if (unreserved(s.ptr[i]))
            buf_char(&b, s.ptr[i]);
        else
            add_escape(&b, s.ptr[i]);
    }
    return buf_take(&b, a);
}

static bool host_char(char c, bool bracketed) {
    if (bracketed) return http_hex_digit(c) >= 0 || (c && strchr(":.%", c));
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || (c && strchr("-._", c));
}

bool url_parse(Arena *a, Str text, Url *out, Err *err) {
    text = str_trim_ascii(text);
    // A query and a name before `@` can hold secrets, so messages leave them out.
    ptrdiff_t question = str_find_char(text, '?');
    Str shown = question < 0 ? text : str_sub(text, 0, (size_t)question);
    if (str_find_char(shown, '@') >= 0) shown = S("the address");
#define BAD(what) return fail(a, err, NET_OTHER, "`%.*s` is not a URL: " what, STR_ARG(shown))
    // A line break here would become one in a request.
    for (size_t i = 0; i < text.len; i++)
        if ((unsigned char)text.ptr[i] < 0x20 || text.ptr[i] == 0x7f) BAD("it has a control character");
    Str scheme, rest;
    if (!str_cut(text, S("://"), &scheme, &rest) || !scheme.len) BAD("no scheme");
    *out = (Url){.scheme = str_lower(a, scheme)};
    if (str_eq(out->scheme, S("http")) || str_eq(out->scheme, S("ws"))) out->port = 80;
    if (str_eq(out->scheme, S("https")) || str_eq(out->scheme, S("wss"))) out->port = 443;

    size_t end = 0;
    while (end < rest.len && !strchr("/?#", rest.ptr[end])) end++;
    Str authority = str_sub(rest, 0, end), path = str_from_pos(rest, end);
    if (str_find_char(authority, '@') >= 0) BAD("a name or password in the address is not supported");
    Str host = authority, port = STR_NONE;
    bool bracketed = authority.len && authority.ptr[0] == '[';
    if (bracketed) {
        ptrdiff_t close = str_find_char(authority, ']');
        if (close < 0) BAD("no `]` after the address");
        host = str_sub(authority, 1, (size_t)close);
        Str after = str_from_pos(authority, (size_t)close + 1);
        if (after.len && after.ptr[0] != ':') BAD("bad port");
        if (after.len) port = str_from_pos(after, 1);
    } else {
        ptrdiff_t colon = str_find_char(authority, ':');
        if (colon >= 0) {
            host = str_sub(authority, 0, (size_t)colon);
            port = str_from_pos(authority, (size_t)colon + 1);
        }
    }
    if (!host.len || host.len > 255) BAD("no host");
    for (size_t i = 0; i < host.len; i++)
        if (!host_char(host.ptr[i], bracketed)) BAD("bad host name");
    out->host = str_lower(a, host);
    if (str_is_some(port) && port.len) {
        uint64_t n;
        if (port.ptr[0] == '+' || !str_to_u64(port, &n) || n > 65535) BAD("bad port");
        out->port = (uint16_t)n;
    }

    ptrdiff_t hash = str_find_char(path, '#');
    if (hash >= 0) path = str_sub(path, 0, (size_t)hash);
    Buf b = {};
    if (!path.len || path.ptr[0] != '/') buf_char(&b, '/');
    for (size_t i = 0; i < path.len; i++) {
        if (path.ptr[i] == ' ' || (unsigned char)path.ptr[i] >= 0x80)
            add_escape(&b, path.ptr[i]);
        else
            buf_char(&b, path.ptr[i]);
    }
    out->path = buf_take(&b, a);
    return true;
#undef BAD
}

// ---- headers --------------------------------------------------------------------------------------------------------

Str header_get(const Headers *h, const char *name) {
    Str want = str_from(name);
    list_for(Header, it, h) if (str_eq_nocase(it->name, want)) return it->value;
    return STR_NONE;
}

void header_set(Arena *a, Headers *h, const char *name, Str value) {
    Str want = str_from(name);
    bool found = false;
    for (size_t i = 0; i < h->len;) {
        if (!str_eq_nocase(h->items[i].name, want)) {
            i++;
        } else if (found) {
            list_remove(h, i);
        } else {
            h->items[i++].value = str_dup(a, value);
            found = true;
        }
    }
    if (!found) list_push(a, h, ((Header){str_dup(a, want), str_dup(a, value)}));
}

bool http_is_token(Str s) {
    for (size_t i = 0; i < s.len; i++) {
        char c = s.ptr[i];
        bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                  (c && strchr("!#$%&'*+-.^_`|~", c));
        if (!ok) return false;
    }
    return s.len > 0;
}

bool http_is_value(Str s) {
    for (size_t i = 0; i < s.len; i++) {
        unsigned char c = (unsigned char)s.ptr[i];
        if ((c < 0x20 && c != '\t') || c == 0x7f) return false;
    }
    return true;
}

bool http_header_line(Str line, Str *name, Str *value) {
    ptrdiff_t colon = str_find_char(line, ':');
    if (colon < 0) return false;
    *name = str_sub(line, 0, (size_t)colon);
    Str v = str_from_pos(line, (size_t)colon + 1);
    while (v.len && (v.ptr[0] == ' ' || v.ptr[0] == '\t')) v = str_from_pos(v, 1);
    while (v.len && (v.ptr[v.len - 1] == ' ' || v.ptr[v.len - 1] == '\t')) v.len--;
    *value = v;
    // A space before the colon or a folded line makes the name no token.
    return http_is_token(*name) && http_is_value(v);
}

bool http_has_token(const Headers *h, const char *name, const char *token) {
    Str want = str_from(name), word = str_from(token);
    list_for(Header, it, h) {
        if (!str_eq_nocase(it->name, want)) continue;
        Str rest = it->value, part;
        while (str_next_split(&rest, ',', &part))
            if (str_eq_nocase(str_trim_ascii(part), word)) return true;
    }
    return false;
}

bool http_content_length(const Headers *h, bool *has, uint64_t *length) {
    *has = false;
    *length = 0;
    list_for(Header, it, h) {
        if (!str_eq_nocase(it->name, S("content-length"))) continue;
        uint64_t n;
        if (!it->value.len || it->value.ptr[0] == '+' || !str_to_u64(it->value, &n)) return false;
        if (*has && n != *length) return false;
        *has = true;
        *length = n;
    }
    return true;
}
