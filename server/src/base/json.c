// The parser follows serde_json 1.0.154 reading from a slice without `float_roundtrip`: the same numbers, the same
// errors at the same columns. The writer prints what serde_json printed (tests/golden/types/README.md).
#include "base/json.h"

#include <math.h>
#include <pthread.h>
#include <stdio.h>

// ---- number tables --------------------------------------------------------------------------------------------------
// Both tables are computed once, under `tables_once`, and only read after that.
enum { POW_MIN = -292, POW_MAX = 324 };
typedef struct U128 {
    uint64_t hi, lo;
} U128;
static double pow10_double[309];               // 1e0..1e308, for reading
static U128 pow10_bits[POW_MAX - POW_MIN + 1]; // the leading 128 bits of 10^k, plus one, for printing
static pthread_once_t tables_once = PTHREAD_ONCE_INIT;

enum { LIMBS = 18 };

// The leading 128 bits of a number of LIMBS 64-bit limbs (least significant first), rounded down.
static U128 leading_bits(const uint64_t *n) {
    int top = LIMBS - 1;
    while (top > 0 && n[top] == 0) top--;
    int shift = __builtin_clzll(n[top]);
    uint64_t a = n[top], b = top > 0 ? n[top - 1] : 0, c = top > 1 ? n[top - 2] : 0;
    if (shift == 0) return (U128){a, b};
    return (U128){a << shift | b >> (64 - shift), b << shift | c >> (64 - shift)};
}

static U128 plus_one(U128 v) {
    v.lo++;
    v.hi += v.lo == 0;
    return v;
}

static void make_tables(void) {
    for (int i = 0; i < 309; i++) {
        char text[16];
        snprintf(text, sizeof(text), "1e%d", i);
        pow10_double[i] = strtod(text, nullptr); // correctly rounded, like the literals serde_json uses
    }
    // 10^k = 5^k * 2^k, and the power of two does not change the leading bits.
    uint64_t n[LIMBS] = {1};
    for (int k = 0; k <= POW_MAX; k++) {
        pow10_bits[k - POW_MIN] = plus_one(leading_bits(n));
        uint64_t carry = 0;
        for (int i = 0; i < LIMBS; i++) {
            unsigned __int128 v = (unsigned __int128)n[i] * 5 + carry;
            n[i] = (uint64_t)v;
            carry = (uint64_t)(v >> 64);
        }
    }
    memset(n, 0, sizeof(n));
    n[LIMBS - 1] = 1ULL << 63;
    for (int k = -1; k >= POW_MIN; k--) {
        uint64_t rest = 0;
        for (int i = LIMBS - 1; i >= 0; i--) {
            unsigned __int128 v = (unsigned __int128)rest << 64 | n[i];
            n[i] = (uint64_t)(v / 5);
            rest = (uint64_t)(v % 5);
        }
        pow10_bits[k - POW_MIN] = plus_one(leading_bits(n));
    }
}

static void need_tables(void) { pthread_once(&tables_once, make_tables); }

// ---- shortest digits (Schubfach) ------------------------------------------------------------------------------------
static int floor_log2_pow10(int e) { return (e * 1741647) >> 19; }

// g * cp / 2^128 (or / 2^96 for a float), with the lowest bit saying whether anything was cut off.
static uint64_t round_to_odd(U128 g, uint64_t cp, bool single) {
    if (single) {
        unsigned __int128 p = (unsigned __int128)g.hi * cp;
        return (uint32_t)(p >> 64) | ((uint32_t)((uint64_t)p >> 32) > 1);
    }
    unsigned __int128 x = (unsigned __int128)g.lo * cp;
    unsigned __int128 y = (unsigned __int128)g.hi * cp;
    unsigned __int128 z = y + (uint64_t)(x >> 64);
    return (uint64_t)(z >> 64) | ((uint64_t)z > 1);
}

// The shortest digits * 10^*exp10 that read back as c * 2^q; the closest to it when several are as short.
static uint64_t shortest(uint64_t c, int q, bool lower_closer, bool single, int *exp10) {
    need_tables();
    bool even = c % 2 == 0;
    uint64_t cbl = 4 * c - 2 + lower_closer, cb = 4 * c, cbr = 4 * c + 2;
    int k = lower_closer ? (q * 1262611 - 524031) >> 22 : (q * 1262611) >> 22;
    int h = q + floor_log2_pow10(-k) + 1;
    U128 g = pow10_bits[-k - POW_MIN];
    if (single) g.hi = g.hi - (g.lo == 0) + 1; // floor to 64 bits, plus one
    uint64_t vbl = round_to_odd(g, cbl << h, single);
    uint64_t vb = round_to_odd(g, cb << h, single);
    uint64_t vbr = round_to_odd(g, cbr << h, single);
    uint64_t lower = vbl + !even, upper = vbr - !even;
    uint64_t s = vb / 4;
    if (s >= 10) {
        uint64_t sp = s / 10;
        bool up = lower <= 40 * sp, wp = 40 * sp + 40 <= upper;
        if (up != wp) {
            *exp10 = k + 1;
            return sp + wp;
        }
    }
    bool u = lower <= 4 * s, w = 4 * s + 4 <= upper;
    *exp10 = k;
    if (u != w) return s + w;
    uint64_t mid = 4 * s + 2;
    return s + (vb > mid || (vb == mid && (s & 1)));
}

// Writes digits * 10^exp10. Plain while the first digit's exponent is in [low, high], else like 1.5e-7.
static size_t layout_float(char *out, bool negative, uint64_t digits, int exp10, int low, int high) {
    char *o = out;
    if (negative) *o++ = '-';
    while (digits && digits % 10 == 0) {
        digits /= 10;
        exp10++;
    }
    char d[24];
    int n = snprintf(d, sizeof(d), "%llu", (unsigned long long)digits);
    int e = digits ? exp10 + n - 1 : 0;
    if (e < low || e > high) {
        *o++ = d[0];
        if (n > 1) {
            *o++ = '.';
            memcpy(o, d + 1, n - 1);
            o += n - 1;
        }
        o += snprintf(o, 8, "e%+d", e);
    } else if (e < 0) {
        *o++ = '0';
        *o++ = '.';
        for (int i = -1; i > e; i--) *o++ = '0';
        memcpy(o, d, n);
        o += n;
    } else {
        for (int i = 0; i <= e; i++) *o++ = i < n ? d[i] : '0';
        *o++ = '.';
        if (e + 1 >= n) *o++ = '0';
        for (int i = e + 1; i < n; i++) *o++ = d[i];
    }
    return (size_t)(o - out);
}

static void put_f64(Buf *out, double v) {
    if (!isfinite(v)) {
        buf_add(out, "null", 4);
        return;
    }
    uint64_t bits;
    memcpy(&bits, &v, 8);
    uint64_t frac = bits & ((1ULL << 52) - 1);
    int biased = (int)(bits >> 52) & 0x7ff;
    uint64_t c = biased ? frac | 1ULL << 52 : frac;
    int q = (biased ? biased : 1) - 1075, exp10 = 0;
    uint64_t digits = 0;
    if (c) digits = shortest(c, q, frac == 0 && biased > 1, false, &exp10);
    char text[48];
    buf_add(out, text, layout_float(text, bits >> 63, digits, exp10, -5, 15));
}

static void put_f32(Buf *out, float v) {
    if (!isfinite(v)) {
        buf_add(out, "null", 4);
        return;
    }
    uint32_t bits;
    memcpy(&bits, &v, 4);
    uint32_t frac = bits & ((1U << 23) - 1);
    int biased = (int)(bits >> 23) & 0xff;
    uint64_t c = biased ? frac | 1U << 23 : frac;
    int q = (biased ? biased : 1) - 150, exp10 = 0;
    uint64_t digits = 0;
    if (c) digits = shortest(c, q, frac == 0 && biased > 1, true, &exp10);
    char text[48];
    buf_add(out, text, layout_float(text, bits >> 31, digits, exp10, -6, 12));
}

// ---- parser ---------------------------------------------------------------------------------------------------------
static const char EOF_VALUE[] = "EOF while parsing a value", EOF_STRING[] = "EOF while parsing a string",
                  EOF_LIST[] = "EOF while parsing a list", EOF_OBJECT[] = "EOF while parsing an object",
                  NOT_VALUE[] = "expected value", BAD_NUMBER[] = "invalid number", RANGE[] = "number out of range",
                  BAD_ESCAPE[] = "invalid escape", LONE[] = "lone leading surrogate in hex escape",
                  HEX_END[] = "unexpected end of hex escape",
                  CONTROL[] = "control character (\\u0000-\\u001F) found while parsing a string";

void jp_init(JsonParser *p, Arena *a, Str text) {
    *p = (JsonParser){.src = text.ptr ? text.ptr : "", .len = text.len, .arena = a, .depth = 128};
}

void jp_free(JsonParser *p) { buf_free(&p->stack); }

static bool fail_at(JsonParser *p, size_t at, const char *msg) {
    p->error = msg;
    p->error_at = at;
    return false;
}
// Right after consuming the byte that is wrong.
static bool fail_read(JsonParser *p, const char *msg) { return fail_at(p, p->pos, msg); }
bool jp_fail_here(JsonParser *p, const char *msg) { return fail_at(p, p->pos < p->len ? p->pos + 1 : p->len, msg); }

void jp_position(const JsonParser *p, size_t at, size_t *line, size_t *column) {
    size_t start = 0, n = 1;
    const char *nl = p->src, *end = p->src + at;
    for (; nl < end && memchr(nl, '\n', (size_t)(end - nl));) {
        nl = memchr(nl, '\n', (size_t)(end - nl));
        nl++;
        start = (size_t)(nl - p->src);
        n++;
    }
    *line = n;
    *column = at - start;
}

int jp_peek(JsonParser *p) {
    while (p->pos < p->len) {
        unsigned char c = (unsigned char)p->src[p->pos];
        if (c != ' ' && c != '\n' && c != '\t' && c != '\r') return c;
        p->pos++;
    }
    return -1;
}

// The byte at the cursor without skipping anything; 0 at the end.
static int here(const JsonParser *p) { return p->pos < p->len ? (unsigned char)p->src[p->pos] : 0; }
static bool is_digit(int c) { return c >= '0' && c <= '9'; }

bool jp_ident(JsonParser *p, const char *word) {
    p->pos++; // the first letter, which the caller saw
    for (const char *w = word + 1; *w; w++) {
        if (p->pos >= p->len) return fail_read(p, EOF_VALUE);
        if (p->src[p->pos++] != *w) return fail_read(p, "expected ident");
    }
    return true;
}

// significand * 10^exponent, the way serde_json computes it: not correctly rounded.
static bool from_parts(JsonParser *p, bool positive, uint64_t significand, int64_t exponent, Json *out) {
    need_tables();
    double f = (double)significand;
    for (;;) {
        int64_t abs = exponent < 0 ? -exponent : exponent;
        if (abs <= 308) {
            if (exponent >= 0) {
                f *= pow10_double[abs];
                if (isinf(f)) return fail_read(p, RANGE);
            } else {
                f /= pow10_double[abs];
            }
            break;
        }
        if (f == 0.0) break;
        if (exponent >= 0) return fail_read(p, RANGE);
        f /= 1e308;
        exponent += 308;
    }
    out->type = J_FLOAT;
    out->f = positive ? f : -f;
    return true;
}

static int64_t clamp_i32(int64_t v) { return v < INT32_MIN ? INT32_MIN : v > INT32_MAX ? INT32_MAX : v; }

static bool parse_exponent(JsonParser *p, bool positive, uint64_t significand, int64_t start, Json *out) {
    p->pos++;
    bool positive_exp = true;
    if (here(p) == '+' || here(p) == '-') positive_exp = p->src[p->pos++] == '+';
    if (p->pos >= p->len) return fail_read(p, EOF_VALUE);
    int c = (unsigned char)p->src[p->pos++];
    if (!is_digit(c)) return fail_read(p, BAD_NUMBER);
    int64_t exp = c - '0';
    while (is_digit(here(p))) {
        int digit = p->src[p->pos++] - '0';
        if (exp * 10 + digit > INT32_MAX) {
            if (significand != 0 && positive_exp) return fail_read(p, RANGE);
            while (is_digit(here(p))) p->pos++;
            out->type = J_FLOAT;
            out->f = positive ? 0.0 : -0.0;
            return true;
        }
        exp = exp * 10 + digit;
    }
    return from_parts(p, positive, significand, clamp_i32(positive_exp ? start + exp : start - exp), out);
}

static bool fits_digit(uint64_t significand, int digit) {
    return significand < UINT64_MAX / 10 || (significand == UINT64_MAX / 10 && digit <= (int)(UINT64_MAX % 10));
}

static bool parse_decimal(JsonParser *p, bool positive, uint64_t significand, int64_t before, Json *out) {
    p->pos++;
    int64_t after = 0;
    bool cut = false;
    while (is_digit(here(p))) {
        int digit = here(p) - '0';
        if (!fits_digit(significand, digit)) {
            while (is_digit(here(p))) p->pos++;
            cut = true;
            break;
        }
        p->pos++;
        significand = significand * 10 + digit;
        after--;
    }
    if (!cut && after == 0) return jp_fail_here(p, p->pos < p->len ? BAD_NUMBER : EOF_VALUE);
    int64_t exponent = clamp_i32(before + after);
    if (here(p) == 'e' || here(p) == 'E') return parse_exponent(p, positive, significand, exponent, out);
    return from_parts(p, positive, significand, exponent, out);
}

// Digits that no longer fit in 64 bits only move the decimal point.
static bool parse_long_integer(JsonParser *p, bool positive, uint64_t significand, Json *out) {
    int64_t exponent = 0;
    for (;;) {
        int c = here(p);
        if (is_digit(c)) {
            p->pos++;
            exponent++;
            continue;
        }
        if (c == '.') return parse_decimal(p, positive, significand, clamp_i32(exponent), out);
        if (c == 'e' || c == 'E') return parse_exponent(p, positive, significand, clamp_i32(exponent), out);
        return from_parts(p, positive, significand, clamp_i32(exponent), out);
    }
}

bool jp_number(JsonParser *p, Json *out) {
    bool positive = true;
    if (here(p) == '-') {
        positive = false;
        p->pos++;
    }
    if (p->pos >= p->len) return fail_read(p, EOF_VALUE);
    int c = (unsigned char)p->src[p->pos++];
    uint64_t significand = 0;
    if (c == '0') {
        if (is_digit(here(p))) return jp_fail_here(p, BAD_NUMBER);
    } else if (is_digit(c)) {
        significand = c - '0';
        while (is_digit(here(p))) {
            int digit = here(p) - '0';
            if (!fits_digit(significand, digit)) {
                if (!parse_long_integer(p, positive, significand, out)) return false;
                out->end = (uint32_t)p->pos;
                return true;
            }
            p->pos++;
            significand = significand * 10 + digit;
        }
    } else {
        return fail_read(p, BAD_NUMBER);
    }
    if (here(p) == '.') {
        if (!parse_decimal(p, positive, significand, 0, out)) return false;
    } else if (here(p) == 'e' || here(p) == 'E') {
        if (!parse_exponent(p, positive, significand, 0, out)) return false;
    } else if (positive) {
        *out = significand <= INT64_MAX ? json_from_i64((int64_t)significand) : json_from_u64(significand);
    } else if (significand != 0 && significand <= (uint64_t)INT64_MAX + 1) {
        *out = json_from_i64((int64_t)(0 - significand));
    } else {
        out->type = J_FLOAT; // -0, and integers below i64
        out->f = -(double)significand;
    }
    out->end = (uint32_t)p->pos;
    return true;
}

// The length of the longest valid UTF-8 prefix.
static size_t utf8_prefix(const unsigned char *s, size_t n) {
    size_t i = 0;
    while (i < n) {
        unsigned char c = s[i];
        if (c < 0x80) {
            i++;
            continue;
        }
        size_t len = c >= 0xc2 && c <= 0xdf ? 2 : c >= 0xe0 && c <= 0xef ? 3 : c >= 0xf0 && c <= 0xf4 ? 4 : 0;
        if (len == 0 || n - i < len) return i;
        unsigned char low = c == 0xe0 ? 0xa0 : c == 0xf0 ? 0x90 : 0x80;
        unsigned char high = c == 0xed ? 0x9f : c == 0xf4 ? 0x8f : 0xbf;
        if (s[i + 1] < low || s[i + 1] > high) return i;
        for (size_t k = 2; k < len; k++)
            if ((s[i + k] & 0xc0) != 0x80) return i;
        i += len;
    }
    return n;
}

static bool hex4(JsonParser *p, uint32_t *out) {
    if (p->len - p->pos < 4) {
        p->pos = p->len;
        return fail_read(p, EOF_STRING);
    }
    uint32_t v = 0;
    bool ok = true;
    for (int i = 0; i < 4; i++) {
        char c = p->src[p->pos++];
        int d = c >= '0' && c <= '9'   ? c - '0'
                : c >= 'a' && c <= 'f' ? c - 'a' + 10
                : c >= 'A' && c <= 'F' ? c - 'A' + 10
                                       : -1;
        ok = ok && d >= 0;
        v = v << 4 | (uint32_t)(d & 15);
    }
    if (!ok) return fail_read(p, BAD_ESCAPE);
    *out = v;
    return true;
}

// After a backslash. Writes the bytes to out and moves *n.
static bool escape(JsonParser *p, char *out, size_t *n) {
    if (p->pos >= p->len) return fail_read(p, EOF_STRING);
    char c = p->src[p->pos++], plain;
    switch (c) {
    case '"':
    case '\\':
    case '/': plain = c; break;
    case 'b': plain = '\b'; break;
    case 'f': plain = '\f'; break;
    case 'n': plain = '\n'; break;
    case 'r': plain = '\r'; break;
    case 't': plain = '\t'; break;
    case 'u': {
        uint32_t cp, low;
        if (!hex4(p, &cp)) return false;
        if (cp >= 0xdc00 && cp <= 0xdfff) return fail_read(p, LONE);
        if (cp >= 0xd800 && cp <= 0xdbff) {
            for (const char *want = "\\u"; *want; want++) {
                if (p->pos >= p->len) return fail_read(p, EOF_STRING);
                if (p->src[p->pos++] != *want) return fail_read(p, HEX_END);
            }
            if (!hex4(p, &low)) return false;
            if (low < 0xdc00 || low > 0xdfff) return fail_read(p, LONE);
            cp = (((cp - 0xd800) << 10) | (low - 0xdc00)) + 0x10000;
        }
        *n += utf8_encode(cp, out + *n);
        return true;
    }
    default: return fail_read(p, BAD_ESCAPE);
    }
    out[(*n)++] = plain;
    return true;
}

// Moves to the next quote, backslash or control byte.
static void skip_plain(JsonParser *p) {
    while (p->pos < p->len) {
        unsigned char c = (unsigned char)p->src[p->pos];
        if (c == '"' || c == '\\' || c < 0x20) return;
        p->pos++;
    }
}

bool jp_string(JsonParser *p, Str *out) {
    p->pos++; // the quote
    // Decoded strings are never longer than their source, so each is written over its own place in a copy.
    if (!p->copy) p->copy = arena_copy(p->arena, p->src, p->len);
    size_t start = p->pos, w = 0;
    char *to = p->copy + start;
    for (;;) {
        size_t from = p->pos;
        skip_plain(p);
        if (start + w != from) memcpy(to + w, p->src + from, p->pos - from);
        w += p->pos - from;
        if (p->pos >= p->len) return fail_read(p, EOF_STRING);
        char c = p->src[p->pos++];
        if (c == '"') break;
        if (c != '\\') return fail_read(p, CONTROL);
        if (!escape(p, to, &w)) return false;
    }
    size_t valid = utf8_prefix((const unsigned char *)to, w);
    if (valid < w) {
        size_t line, column;
        jp_position(p, p->pos, &line, &column);
        return fail_at(p, p->pos - MIN(column, w - valid), "invalid unicode code point");
    }
    to[w] = '\0'; // at or before the closing quote
    *out = (Str){to, w};
    return true;
}

static bool ignore_string(JsonParser *p) {
    p->pos++;
    for (;;) {
        skip_plain(p);
        if (p->pos >= p->len) return fail_read(p, EOF_STRING);
        char c = p->src[p->pos];
        if (c != '"' && c != '\\') return fail_read(p, CONTROL);
        p->pos++;
        if (c == '"') return true;
        if (p->pos >= p->len) return fail_read(p, EOF_STRING);
        char e = p->src[p->pos++];
        if (e == 'u') {
            uint32_t unused;
            if (!hex4(p, &unused)) return false;
        } else if (!e || !strchr("\"\\/bfnrt", e)) {
            return fail_read(p, BAD_ESCAPE);
        }
    }
}

// A number that is skipped is not converted, so it cannot be out of range.
static bool ignore_number(JsonParser *p) {
    if (here(p) == '-') p->pos++;
    int c = here(p);
    if (p->pos < p->len) p->pos++;
    if (c == '0') {
        if (is_digit(here(p))) return jp_fail_here(p, BAD_NUMBER);
    } else if (is_digit(c)) {
        while (is_digit(here(p))) p->pos++;
    } else {
        return fail_read(p, BAD_NUMBER);
    }
    if (here(p) == '.') {
        p->pos++;
        if (!is_digit(here(p))) return jp_fail_here(p, BAD_NUMBER);
        while (is_digit(here(p))) p->pos++;
    }
    if (here(p) == 'e' || here(p) == 'E') {
        p->pos++;
        if (here(p) == '+' || here(p) == '-') p->pos++;
        c = here(p);
        if (p->pos < p->len) p->pos++;
        if (!is_digit(c)) return fail_read(p, BAD_NUMBER);
        while (is_digit(here(p))) p->pos++;
    }
    return true;
}

bool jp_enter(JsonParser *p) {
    if (p->depth <= 1) return jp_fail_here(p, "recursion limit exceeded");
    p->depth--;
    p->pos++;
    return true;
}

bool jp_seq_next(JsonParser *p, bool *first, bool *more) {
    int c = jp_peek(p);
    if (c < 0) return jp_fail_here(p, EOF_LIST);
    *more = c != ']';
    if (c == ']') return true;
    if (*first) {
        *first = false;
        return true;
    }
    if (c != ',') return jp_fail_here(p, "expected `,` or `]`");
    p->pos++;
    c = jp_peek(p);
    if (c == ']') return jp_fail_here(p, "trailing comma");
    if (c < 0) return jp_fail_here(p, EOF_VALUE);
    return true;
}

bool jp_map_next(JsonParser *p, bool *first, bool *more) {
    int c = jp_peek(p);
    if (c < 0) return jp_fail_here(p, EOF_OBJECT);
    *more = c != '}';
    if (c == '}') return true;
    if (*first) {
        *first = false;
    } else {
        if (c != ',') return jp_fail_here(p, "expected `,` or `}`");
        p->pos++;
        c = jp_peek(p);
        if (c == '}') return jp_fail_here(p, "trailing comma");
        if (c < 0) return jp_fail_here(p, EOF_VALUE);
    }
    return c == '"' || jp_fail_here(p, "key must be a string");
}

bool jp_colon(JsonParser *p) {
    int c = jp_peek(p);
    if (c != ':') return jp_fail_here(p, c < 0 ? EOF_OBJECT : "expected `:`");
    p->pos++;
    return true;
}

bool jp_end_seq(JsonParser *p) {
    p->depth++;
    int c = jp_peek(p);
    if (c == ']') {
        p->pos++;
        return true;
    }
    if (c < 0) return jp_fail_here(p, EOF_LIST);
    if (c == ',') {
        p->pos++;
        if (jp_peek(p) == ']') return jp_fail_here(p, "trailing comma");
    }
    return jp_fail_here(p, "trailing characters");
}

bool jp_end_map(JsonParser *p) {
    p->depth++;
    int c = jp_peek(p);
    if (c == '}') {
        p->pos++;
        return true;
    }
    return jp_fail_here(p, c < 0 ? EOF_OBJECT : c == ',' ? "trailing comma" : "trailing characters");
}

static int by_key(const void *a, const void *b, void *fields) {
    uint32_t i = *(const uint32_t *)a, j = *(const uint32_t *)b;
    const JsonField *f = fields;
    int c = str_cmp(f[i].key, f[j].key);
    return c ? c : (i > j) - (i < j);
}

size_t json_dedupe(JsonField *f, size_t n) {
    if (n < 2) return n;
    if (n <= 16) {
        size_t kept = 0;
        for (size_t i = 0; i < n; i++) {
            size_t j = 0;
            while (j < kept && !str_eq(f[j].key, f[i].key)) j++;
            if (j < kept)
                f[j].value = f[i].value;
            else
                f[kept++] = f[i];
        }
        return kept;
    }
    // Sorting keeps big objects fast, also ones built to collide in a hash table.
    uint32_t *order = xmalloc(n * sizeof(*order));
    bool *repeated = xmalloc(n);
    for (size_t i = 0; i < n; i++) order[i] = (uint32_t)i;
    sort_with(order, n, sizeof(*order), by_key, f);
    for (size_t i = 0, j = 1; i < n; i = j++) {
        while (j < n && str_eq(f[order[i]].key, f[order[j]].key)) repeated[order[j++]] = true;
        f[order[i]].value = f[order[j - 1]].value;
    }
    size_t kept = 0;
    for (size_t i = 0; i < n; i++)
        if (!repeated[i]) f[kept++] = f[i];
    free(order);
    free(repeated);
    return kept;
}

static bool parse_array(JsonParser *p, Json *out) {
    if (!jp_enter(p)) return false;
    size_t base = p->stack.len;
    bool first = true, more = false;
    for (;;) {
        if (!jp_seq_next(p, &first, &more)) return false;
        if (!more) break;
        Json item;
        if (!jp_value(p, &item)) return false;
        buf_add(&p->stack, &item, sizeof(item));
    }
    size_t count = (p->stack.len - base) / sizeof(Json);
    *out = json_arr();
    if (count) {
        out->arr.items = arena_copy(p->arena, p->stack.ptr + base, count * sizeof(Json));
        out->arr.len = out->arr.cap = count;
    }
    p->stack.len = base;
    return jp_end_seq(p);
}

static bool parse_object(JsonParser *p, Json *out) {
    if (!jp_enter(p)) return false;
    size_t base = p->stack.len;
    bool first = true, more = false;
    for (;;) {
        if (!jp_map_next(p, &first, &more)) return false;
        if (!more) break;
        JsonField field;
        if (!jp_string(p, &field.key) || !jp_colon(p) || !jp_value(p, &field.value)) return false;
        buf_add(&p->stack, &field, sizeof(field));
    }
    size_t count = (p->stack.len - base) / sizeof(JsonField);
    *out = json_obj();
    if (count) {
        JsonField *fields = (JsonField *)(void *)(p->stack.ptr + base);
        if (!p->keep_dups) count = json_dedupe(fields, count);
        out->obj.fields = arena_copy(p->arena, fields, count * sizeof(JsonField));
        out->obj.len = out->obj.cap = count;
    }
    p->stack.len = base;
    return jp_end_map(p);
}

bool jp_value(JsonParser *p, Json *out) {
    *out = json_null();
    int c = jp_peek(p);
    bool ok;
    switch (c) {
    case -1: return jp_fail_here(p, EOF_VALUE);
    case 'n': ok = jp_ident(p, "null"); break;
    case 't':
        ok = jp_ident(p, "true");
        *out = json_from_bool(true);
        break;
    case 'f':
        ok = jp_ident(p, "false");
        *out = json_from_bool(false);
        break;
    case '"':
        out->type = J_STR;
        ok = jp_string(p, &out->s);
        break;
    case '[': ok = parse_array(p, out); break;
    case '{': ok = parse_object(p, out); break;
    default:
        if (c != '-' && !is_digit(c)) return jp_fail_here(p, NOT_VALUE);
        ok = jp_number(p, out);
    }
    out->end = (uint32_t)p->pos;
    return ok;
}

// Iterative and without a nesting limit, like serde_json skipping a value nobody reads.
static bool ignore_nested(JsonParser *p, Buf *open) {
    for (;;) {
        int c = jp_peek(p);
        if (c < 0) return jp_fail_here(p, EOF_VALUE);
        bool opened = c == '[' || c == '{';
        if (opened) {
            buf_char(open, (char)c);
            p->pos++;
        } else if (c == '"') {
            if (!ignore_string(p)) return false;
        } else if (c == 'n' || c == 't' || c == 'f') {
            if (!jp_ident(p, c == 'n' ? "null" : c == 't' ? "true" : "false")) return false;
        } else if (c == '-' || is_digit(c)) {
            if (!ignore_number(p)) return false;
        } else {
            return jp_fail_here(p, NOT_VALUE);
        }
        // After a value or an opening bracket: close what ends here, then go to the next value.
        bool comma = !opened;
        for (;;) {
            if (!open->len) return true;
            char frame = open->ptr[open->len - 1];
            c = jp_peek(p);
            if (c < 0) return jp_fail_here(p, frame == '[' ? EOF_LIST : EOF_OBJECT);
            if (c == (frame == '[' ? ']' : '}')) {
                p->pos++;
                open->len--;
                comma = true;
                continue;
            }
            if (comma) {
                if (c != ',') return jp_fail_here(p, frame == '[' ? "expected `,` or `]`" : "expected `,` or `}`");
                p->pos++;
            }
            if (frame == '{') {
                c = jp_peek(p);
                if (c != '"') return jp_fail_here(p, c < 0 ? EOF_OBJECT : "key must be a string");
                if (!ignore_string(p) || !jp_colon(p)) return false;
            }
            break;
        }
    }
}

bool jp_ignore(JsonParser *p) {
    Buf open = {};
    bool ok = ignore_nested(p, &open);
    buf_free(&open);
    return ok;
}

bool json_parse(Arena *a, Str text, Json *out, Err *err) {
    if (text.len >= UINT32_MAX) return fail(a, err, 0, "JSON document too large");
    JsonParser p;
    jp_init(&p, a, text);
    bool ok = jp_value(&p, out) && (jp_peek(&p) < 0 || jp_fail_here(&p, "trailing characters"));
    jp_free(&p);
    if (ok) return true;
    size_t line, column;
    jp_position(&p, p.error_at, &line, &column);
    return fail(a, err, 0, "%s at line %zu column %zu", p.error, line, column);
}

// ---- the tree -------------------------------------------------------------------------------------------------------
Json json_null(void) { return (Json){.type = J_NULL}; }
Json json_from_bool(bool b) { return (Json){.type = J_BOOL, .b = b}; }
Json json_from_i64(int64_t i) { return (Json){.type = J_INT, .i = i}; }
Json json_from_u64(uint64_t u) { return u <= INT64_MAX ? json_from_i64((int64_t)u) : (Json){.type = J_UINT, .u = u}; }
Json json_from_f64(double f) { return isfinite(f) ? (Json){.type = J_FLOAT, .f = f} : json_null(); }
Json json_from_str(Str s) { return str_is_some(s) ? (Json){.type = J_STR, .s = s} : json_null(); }
Json json_lit(const char *s) { return json_from_str(str_from(s)); }
Json json_obj(void) { return (Json){.type = J_OBJ, .obj = {nullptr, 0, 0}}; }
Json json_arr(void) { return (Json){.type = J_ARR, .arr = {nullptr, 0, 0}}; }

static JsonField *find_field(const Json *obj, Str key) {
    if (!obj || obj->type != J_OBJ) return nullptr;
    for (size_t i = 0; i < obj->obj.len; i++)
        if (str_eq(obj->obj.fields[i].key, key)) return &obj->obj.fields[i];
    return nullptr;
}

const Json *json_get_str(const Json *obj, Str key) {
    JsonField *f = find_field(obj, key);
    return f ? &f->value : nullptr;
}
const Json *json_get(const Json *obj, const char *key) { return json_get_str(obj, str_from(key)); }
const Json *json_at(const Json *arr, size_t i) {
    return arr && arr->type == J_ARR && i < arr->arr.len ? &arr->arr.items[i] : nullptr;
}

const Json *json_path(const Json *v, const char *path) {
    Str rest = str_from(path), part;
    for (bool more = true; v && more;) {
        more = str_cut(rest, S("."), &part, &rest);
        uint64_t index;
        if (v->type == J_ARR)
            v = str_to_u64(part, &index) ? json_at(v, index) : nullptr;
        else
            v = json_get_str(v, part);
    }
    return v;
}

Str json_str(const Json *v) { return v && v->type == J_STR ? v->s : STR_NONE; }
bool json_bool(const Json *v, bool otherwise) { return v && v->type == J_BOOL ? v->b : otherwise; }

bool json_f64(const Json *v, double *out) {
    if (!v) return false;
    if (v->type == J_INT)
        *out = (double)v->i;
    else if (v->type == J_UINT)
        *out = (double)v->u;
    else if (v->type == J_FLOAT)
        *out = v->f;
    else
        return false;
    return true;
}

bool json_i64(const Json *v, int64_t *out) {
    if (!v || v->type != J_INT) return false;
    *out = v->i;
    return true;
}

bool json_u64(const Json *v, uint64_t *out) {
    if (v && v->type == J_UINT)
        *out = v->u;
    else if (v && v->type == J_INT && v->i >= 0)
        *out = (uint64_t)v->i;
    else
        return false;
    return true;
}

static Json *add_field(Arena *a, Json *obj, Str key, Json value) {
    if (obj->obj.len == obj->obj.cap)
        obj->obj.fields = list_grow_(a, obj->obj.fields, &obj->obj.cap, sizeof(JsonField));
    obj->obj.fields[obj->obj.len++] = (JsonField){key, value};
    return &obj->obj.fields[obj->obj.len - 1].value;
}

Json *json_set_str(Arena *a, Json *obj, Str key, Json value) {
    if (obj->type == J_NULL) *obj = json_obj();
    if (obj->type != J_OBJ) die("json_set on a value that is not an object");
    JsonField *f = find_field(obj, key);
    if (!f) return add_field(a, obj, key, value);
    f->value = value;
    return &f->value;
}
Json *json_set(Arena *a, Json *obj, const char *key, Json value) { return json_set_str(a, obj, str_from(key), value); }

Json *json_push(Arena *a, Json *arr, Json value) {
    if (arr->type == J_NULL) *arr = json_arr();
    if (arr->type != J_ARR) die("json_push on a value that is not an array");
    list_push(a, &arr->arr, value);
    return &arr->arr.items[arr->arr.len - 1];
}

void json_remove(Json *obj, const char *key) {
    JsonField *f = find_field(obj, str_from(key));
    if (f) *f = obj->obj.fields[--obj->obj.len];
}

Json json_const(Arena *a, const char *text) {
    Json v;
    Err err = {};
    if (!json_parse(a, str_from(text), &v, &err)) die("constant JSON: %.*s: %s", STR_ARG(err.msg), text);
    return v;
}

// Objects compare without regard to order, as serde_json's maps do.
static bool same_fields(const Json *a, const Json *b) {
    size_t n = a->obj.len, i = 0;
    const JsonField *x = a->obj.fields, *y = b->obj.fields;
    for (; i < n && str_eq(x[i].key, y[i].key); i++)
        if (!json_eq(&x[i].value, &y[i].value)) return false;
    if (i == n) return true;
    Arena *tmp = arena_new();
    Index *ix = index_new(tmp, n - i);
    for (size_t j = i; j < n; j++) index_put(ix, y[j].key, j);
    bool same = true;
    size_t at;
    for (size_t j = i; j < n && same; j++) same = index_get(ix, x[j].key, &at) && json_eq(&x[j].value, &y[at].value);
    arena_free(tmp);
    return same;
}

bool json_eq(const Json *a, const Json *b) {
    if (a->type != b->type) return false;
    switch (a->type) {
    case J_NULL: return true;
    case J_BOOL: return a->b == b->b;
    case J_INT: return a->i == b->i;
    case J_UINT: return a->u == b->u;
    case J_FLOAT: return a->f == b->f;
    case J_STR: return str_eq(a->s, b->s);
    case J_ARR:
        if (a->arr.len != b->arr.len) return false;
        for (size_t i = 0; i < a->arr.len; i++)
            if (!json_eq(&a->arr.items[i], &b->arr.items[i])) return false;
        return true;
    case J_OBJ: return a->obj.len == b->obj.len && same_fields(a, b);
    }
    return false;
}

Json json_copy(Arena *a, const Json *v) {
    Json out = *v;
    if (v->type == J_STR) {
        out.s = str_dup(a, v->s);
    } else if (v->type == J_ARR) {
        out.arr.cap = v->arr.len;
        out.arr.items = v->arr.len ? NEW_N(a, Json, v->arr.len) : nullptr;
        for (size_t i = 0; i < v->arr.len; i++) out.arr.items[i] = json_copy(a, &v->arr.items[i]);
    } else if (v->type == J_OBJ) {
        out.obj.cap = v->obj.len;
        out.obj.fields = v->obj.len ? NEW_N(a, JsonField, v->obj.len) : nullptr;
        for (size_t i = 0; i < v->obj.len; i++)
            out.obj.fields[i] = (JsonField){str_dup(a, v->obj.fields[i].key), json_copy(a, &v->obj.fields[i].value)};
    }
    return out;
}

// ---- text -----------------------------------------------------------------------------------------------------------
static void put_string(Buf *out, Str s) {
    buf_char(out, '"');
    size_t done = 0;
    for (size_t i = 0; i < s.len; i++) {
        unsigned char c = (unsigned char)s.ptr[i];
        if (c >= 0x20 && c != '"' && c != '\\') continue;
        buf_add(out, s.ptr + done, i - done);
        done = i + 1;
        char esc[6] = {'\\', (char)c, '0', '0', "0123456789abcdef"[c >> 4], "0123456789abcdef"[c & 15]};
        size_t n = 2;
        switch (c) {
        case '"':
        case '\\': break;
        case '\b': esc[1] = 'b'; break;
        case '\f': esc[1] = 'f'; break;
        case '\n': esc[1] = 'n'; break;
        case '\r': esc[1] = 'r'; break;
        case '\t': esc[1] = 't'; break;
        default: esc[1] = 'u'; n = 6;
        }
        buf_add(out, esc, n);
    }
    if (s.len > done) buf_add(out, s.ptr + done, s.len - done);
    buf_char(out, '"');
}

static void put_newline(Buf *out, int depth) {
    buf_char(out, '\n');
    for (int i = 0; i < depth; i++) buf_add(out, "  ", 2);
}

static void put_tree(Buf *out, const Json *v, bool pretty, int depth) {
    char text[24];
    switch (v->type) {
    case J_NULL: buf_add(out, "null", 4); break;
    case J_BOOL: buf_add(out, v->b ? "true" : "false", v->b ? 4 : 5); break;
    case J_INT: buf_add(out, text, (size_t)snprintf(text, sizeof(text), "%lld", (long long)v->i)); break;
    case J_UINT: buf_add(out, text, (size_t)snprintf(text, sizeof(text), "%llu", (unsigned long long)v->u)); break;
    case J_FLOAT: put_f64(out, v->f); break;
    case J_STR: put_string(out, v->s); break;
    case J_ARR:
    case J_OBJ: {
        bool obj = v->type == J_OBJ;
        size_t n = json_len(v);
        buf_char(out, obj ? '{' : '[');
        for (size_t i = 0; i < n; i++) {
            if (i) buf_char(out, ',');
            if (pretty) put_newline(out, depth + 1);
            if (obj) {
                put_string(out, v->obj.fields[i].key);
                buf_add(out, ": ", pretty ? 2 : 1);
            }
            put_tree(out, obj ? &v->obj.fields[i].value : &v->arr.items[i], pretty, depth + 1);
        }
        if (pretty && n) put_newline(out, depth);
        buf_char(out, obj ? '}' : ']');
        break;
    }
    }
}

static Str text_of(Arena *a, const Json *v, bool pretty) {
    Buf b = {};
    put_tree(&b, v, pretty, 0);
    return buf_take(&b, a);
}
Str json_text(Arena *a, const Json *v) { return text_of(a, v, false); }
Str json_text_pretty(Arena *a, const Json *v) { return text_of(a, v, true); }

// ---- the stream -----------------------------------------------------------------------------------------------------
JsonWriter jw_text(Buf *out) { return (JsonWriter){.out = out}; }
JsonWriter jw_text_widened(Buf *out) { return (JsonWriter){.out = out, .widen_f32 = true}; }
JsonWriter jw_tree(Arena *a) { return (JsonWriter){.tree = a}; }

// Puts a finished value or a new container into the tree and returns where it is.
static Json *tree_add(JsonWriter *w, Json v) {
    if (w->depth == 0) {
        w->root = v;
        return &w->root;
    }
    Json *in = w->stack[w->depth - 1];
    return in->type == J_ARR ? json_push(w->tree, in, v) : add_field(w->tree, in, w->key, v);
}

static void separate(JsonWriter *w) {
    if (w->after_key) {
        w->after_key = false;
        return;
    }
    if (w->need_comma) buf_char(w->out, ',');
    if (w->pretty && w->depth > 0) put_newline(w->out, w->depth);
}

static void open_container(JsonWriter *w, bool obj) {
    if (w->tree) {
        if (w->depth >= (int)COUNT_OF(w->stack)) die("JSON nested too deeply");
        w->stack[w->depth] = tree_add(w, obj ? json_obj() : json_arr());
    } else {
        separate(w);
        buf_char(w->out, obj ? '{' : '[');
    }
    w->depth++;
    w->need_comma = false;
}

static void close_container(JsonWriter *w, bool obj) {
    w->depth--;
    if (w->tree) {
        Json *v = w->stack[w->depth];
        if (obj) v->obj.len = json_dedupe(v->obj.fields, v->obj.len);
    } else {
        if (w->pretty && w->need_comma) put_newline(w->out, w->depth);
        buf_char(w->out, obj ? '}' : ']');
    }
    w->need_comma = true;
}

void jw_obj(JsonWriter *w) { open_container(w, true); }
void jw_obj_end(JsonWriter *w) { close_container(w, true); }
void jw_arr(JsonWriter *w) { open_container(w, false); }
void jw_arr_end(JsonWriter *w) { close_container(w, false); }

void jw_key(JsonWriter *w, Str key) {
    if (w->tree) {
        w->key = str_dup(w->tree, str_is_some(key) ? key : S(""));
        return;
    }
    separate(w);
    put_string(w->out, key);
    buf_add(w->out, ": ", w->pretty ? 2 : 1);
    w->after_key = true;
}

static void scalar(JsonWriter *w, Json v) {
    if (w->tree) {
        tree_add(w, v);
    } else {
        separate(w);
        put_tree(w->out, &v, false, 0);
    }
    w->need_comma = true;
}

void jw_str(JsonWriter *w, Str s) { scalar(w, json_from_str(w->tree ? str_dup(w->tree, s) : s)); }
void jw_bool(JsonWriter *w, bool v) { scalar(w, json_from_bool(v)); }
void jw_i64(JsonWriter *w, int64_t v) { scalar(w, json_from_i64(v)); }
void jw_u64(JsonWriter *w, uint64_t v) { scalar(w, json_from_u64(v)); }
void jw_f64(JsonWriter *w, double v) { scalar(w, json_from_f64(v)); }
void jw_null(JsonWriter *w) { scalar(w, json_null()); }

void jw_f32(JsonWriter *w, float v) {
    if (w->tree || w->widen_f32) {
        scalar(w, json_from_f64((double)v));
        return;
    }
    separate(w);
    put_f32(w->out, v);
    w->need_comma = true;
}

void jw_json(JsonWriter *w, const Json *v) {
    if (w->tree) {
        tree_add(w, json_copy(w->tree, v));
    } else {
        separate(w);
        put_tree(w->out, v, w->pretty, w->depth);
    }
    w->need_comma = true;
}
