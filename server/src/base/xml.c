// A pull parser for XML. What it gives is what the Rust server relied on in quick-xml:
//   - A document that ends between tags with elements still open ends in XML_EOF with depth > 0 (a .vtu cut short, or
//     cut before its appended data, is still read). One that ends inside a tag, comment or CDATA section is an error.
//   - Text is not trimmed and line ends are not normalized. A CDATA section is an XML_TEXT of its own, so the text of
//     an element can come in several events.
//   - Names keep their prefix. Comments, processing instructions and the XML declaration give no event.
#include "base/text.h"

enum { MAX_ATTRS = 1000 }; // duplicates are found by comparing every pair

void xml_open(Xml *x, Arena *a, Str src) {
    memset(x, 0, sizeof(*x));
    x->a = a;
    x->src = src.ptr ? src : S("");
    if (str_starts(x->src, S("\xEF\xBB\xBF"))) x->pos = 3;
}

static XmlEvent broken(Xml *x, size_t at, const char *what) {
    fail(x->a, &x->err, 0, "%s at byte %zu", what, at);
    return XML_ERROR;
}

static bool is_space(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r'; }
static bool is_name_char(char c) {
    return c && !is_space(c) && c != '/' && c != '>' && c != '<' && c != '=' && c != '"' && c != '\'' && c != '&';
}

static void skip_space(Xml *x) {
    while (x->pos < x->src.len && is_space(x->src.ptr[x->pos])) x->pos++;
}
static bool take(Xml *x, char c) {
    if (x->pos >= x->src.len || x->src.ptr[x->pos] != c) return false;
    x->pos++;
    return true;
}
static bool take_str(Xml *x, Str s) {
    if (!str_starts(str_from_pos(x->src, x->pos), s)) return false;
    x->pos += s.len;
    return true;
}
static Str take_name(Xml *x) {
    size_t from = x->pos;
    while (x->pos < x->src.len && is_name_char(x->src.ptr[x->pos])) x->pos++;
    return (Str){x->src.ptr + from, x->pos - from};
}
// Moves past the next `end`; `before` is what was in front of it.
static bool skip_past(Xml *x, Str end, Str *before) {
    Str rest = str_from_pos(x->src, x->pos);
    const char *found = rest.len ? memmem(rest.ptr, rest.len, end.ptr, end.len) : nullptr;
    if (!found) return false;
    size_t n = (size_t)(found - rest.ptr);
    if (before) *before = (Str){rest.ptr, n};
    x->pos += n + end.len;
    return true;
}

// The code point of `#…` (without the & and ;), or 0 when it is not one.
static uint32_t char_reference(Str name) {
    size_t i = 1;
    uint32_t base = 10, cp = 0;
    if (i < name.len && name.ptr[i] == 'x') base = 16, i++;
    if (i >= name.len) return 0;
    for (; i < name.len; i++) {
        char c = name.ptr[i];
        uint32_t d = c >= '0' && c <= '9'   ? (uint32_t)(c - '0')
                     : c >= 'a' && c <= 'f' ? (uint32_t)(c - 'a') + 10
                     : c >= 'A' && c <= 'F' ? (uint32_t)(c - 'A') + 10
                                            : base;
        if (d >= base) return 0;
        cp = cp * base + d;
        if (cp > 0x10FFFF) return 0;
    }
    return cp >= 0xD800 && cp <= 0xDFFF ? 0 : cp;
}

// Replaces the entities of `raw`. Returns `raw` itself when there are none.
static bool unescape(Xml *x, Str raw, Str *out) {
    const char *amp = raw.len ? memchr(raw.ptr, '&', raw.len) : nullptr;
    if (!amp) {
        *out = raw;
        return true;
    }
    static const struct {
        Str name;
        char c;
    } named[] = {
        {S("amp"), '&'}, {S("lt"), '<'}, {S("gt"), '>'}, {S("quot"), '"'}, {S("apos"), '\''},
    };
    char *text = arena_alloc(x->a, raw.len); // every entity is longer than what it stands for
    const char *p = raw.ptr, *end = raw.ptr + raw.len;
    size_t len = 0;
    while (amp) {
        memcpy(text + len, p, (size_t)(amp - p));
        len += (size_t)(amp - p);
        const char *semi = memchr(amp + 1, ';', (size_t)(end - amp - 1));
        if (!semi) return broken(x, (size_t)(amp - x->src.ptr), "an entity without `;`") != XML_ERROR;
        Str name = {amp + 1, (size_t)(semi - amp - 1)};
        uint32_t cp = 0;
        if (name.len && name.ptr[0] == '#')
            cp = char_reference(name);
        else
            for (size_t i = 0; i < COUNT_OF(named); i++)
                if (str_eq(name, named[i].name)) cp = (unsigned char)named[i].c;
        if (!cp) return broken(x, (size_t)(amp - x->src.ptr), "an unknown entity") != XML_ERROR;
        len += utf8_encode(cp, text + len);
        p = semi + 1;
        amp = p < end ? memchr(p, '&', (size_t)(end - p)) : nullptr;
    }
    memcpy(text + len, p, (size_t)(end - p));
    *out = (Str){text, len + (size_t)(end - p)};
    return true;
}

static XmlEvent end_tag(Xml *x, size_t at) {
    Str name = take_name(x);
    skip_space(x);
    if (!take(x, '>')) return broken(x, at, "a closing tag that is not closed");
    if (x->depth == 0) return broken(x, at, "a closing tag has no opening tag");
    if (!str_eq(name, x->stack[x->depth - 1])) return broken(x, at, "a closing tag does not match the opening tag");
    x->depth--;
    x->name = name;
    return XML_END;
}

static XmlEvent start_tag(Xml *x, size_t at) {
    x->name = take_name(x);
    if (x->name.len == 0) return broken(x, at, "a tag without a name");
    x->attrs.len = 0;
    for (;;) {
        skip_space(x);
        bool empty = take(x, '/');
        if (take(x, '>')) {
            if (x->depth >= (int)COUNT_OF(x->stack)) return broken(x, at, "elements are nested too deeply");
            if (empty) return XML_EMPTY;
            x->stack[x->depth++] = x->name;
            return XML_START;
        }
        if (empty || x->pos >= x->src.len) return broken(x, at, "a tag that is not closed");
        XmlAttr attr;
        attr.name = take_name(x);
        if (attr.name.len == 0) return broken(x, x->pos, "a bad attribute");
        skip_space(x);
        if (!take(x, '=')) return broken(x, x->pos, "an attribute without a value");
        skip_space(x);
        char quote = 0;
        if (take(x, '"'))
            quote = '"';
        else if (take(x, '\''))
            quote = '\'';
        else
            return broken(x, x->pos, "an attribute value without quotes");
        Str raw;
        if (!skip_past(x, (Str){&quote, 1}, &raw)) return broken(x, at, "an attribute value that is not closed");
        if (!unescape(x, raw, &attr.value)) return XML_ERROR;
        list_for(XmlAttr, other,
                 &x->attrs) if (str_eq(other->name, attr.name)) return broken(x, at, "an attribute appears twice");
        if (x->attrs.len >= MAX_ATTRS) return broken(x, at, "too many attributes");
        list_push(x->a, &x->attrs, attr);
    }
}

XmlEvent xml_next(Xml *x) {
    if (x->err.msg.ptr) return XML_ERROR;
    for (;;) {
        if (x->pos >= x->src.len) return XML_EOF;
        size_t at = x->pos;
        if (x->src.ptr[at] != '<') {
            const char *lt = memchr(x->src.ptr + at, '<', x->src.len - at);
            x->pos = lt ? (size_t)(lt - x->src.ptr) : x->src.len;
            if (!unescape(x, str_sub(x->src, at, x->pos), &x->text)) return XML_ERROR;
            return XML_TEXT;
        }
        x->pos++;
        if (take(x, '/')) return end_tag(x, at);
        if (take(x, '?')) {
            if (!skip_past(x, S("?>"), nullptr)) return broken(x, at, "a processing instruction that is not closed");
        } else if (take_str(x, S("!--"))) {
            if (!skip_past(x, S("-->"), nullptr)) return broken(x, at, "a comment that is not closed");
        } else if (take_str(x, S("![CDATA["))) {
            if (!skip_past(x, S("]]>"), &x->text)) return broken(x, at, "a CDATA section that is not closed");
            return XML_TEXT;
        } else if (take(x, '!')) {
            return broken(x, at, "a DOCTYPE or other declaration is not accepted");
        } else {
            return start_tag(x, at);
        }
    }
}

Str xml_attr(const Xml *x, const char *name) {
    Str wanted = str_from(name);
    list_for(const XmlAttr, attr, &x->attrs) if (str_eq(attr->name, wanted)) return attr->value;
    return STR_NONE;
}

Str xml_escape(Arena *a, Str s) {
    Buf b = {};
    for (size_t i = 0; i < s.len; i++) {
        switch (s.ptr[i]) {
        case '&': buf_str(&b, S("&amp;")); break;
        case '<': buf_str(&b, S("&lt;")); break;
        case '>': buf_str(&b, S("&gt;")); break;
        case '"': buf_str(&b, S("&quot;")); break;
        case '\'': buf_str(&b, S("&apos;")); break;
        default: buf_char(&b, s.ptr[i]);
        }
    }
    return buf_take(&b, a);
}
