// Strings, UTF-8, and numbers to and from text, all as Rust's standard library does them.
// NOLINTBEGIN(bugprone-signed-bitwise): the signed operands here are small non-negative constants and counters.
#include "base/base.h"
#include <errno.h>
#include <locale.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>

// ---- strings --------------------------------------------------------------------------------------------------------
Str str_from(const char *cstr) { return cstr ? (Str){cstr, strlen(cstr)} : STR_NONE; }

int str_cmp(Str a, Str b) {
    size_t n = MIN(a.len, b.len);
    int c = n ? memcmp(a.ptr, b.ptr, n) : 0;
    if (c) return c < 0 ? -1 : 1;
    return a.len < b.len ? -1 : a.len > b.len ? 1 : 0;
}

static char lower(char c) { return c >= 'A' && c <= 'Z' ? (char)(c + 32) : c; }

bool str_eq_nocase(Str a, Str b) {
    if (a.len != b.len) return false;
    for (size_t i = 0; i < a.len; i++)
        if (lower(a.ptr[i]) != lower(b.ptr[i])) return false;
    return true;
}

bool str_starts(Str s, Str prefix) {
    return prefix.len <= s.len && (!prefix.len || memcmp(s.ptr, prefix.ptr, prefix.len) == 0);
}

bool str_ends(Str s, Str suffix) {
    return suffix.len <= s.len && (!suffix.len || memcmp(s.ptr + s.len - suffix.len, suffix.ptr, suffix.len) == 0);
}

ptrdiff_t str_find(Str s, Str needle) {
    if (!needle.len) return 0;
    if (needle.len > s.len) return -1;
    const char *p = memmem(s.ptr, s.len, needle.ptr, needle.len);
    return p ? p - s.ptr : -1;
}

ptrdiff_t str_find_char(Str s, char c) {
    const char *p = s.len ? memchr(s.ptr, (unsigned char)c, s.len) : nullptr;
    return p ? p - s.ptr : -1;
}

ptrdiff_t str_rfind_char(Str s, char c) {
    const char *p = s.len ? memrchr(s.ptr, (unsigned char)c, s.len) : nullptr;
    return p ? p - s.ptr : -1;
}

Str str_sub(Str s, size_t from, size_t to) {
    if (!s.ptr) return s;
    if (to > s.len) to = s.len;
    if (from > to) from = to;
    return (Str){s.ptr + from, to - from};
}

Str str_from_pos(Str s, size_t from) { return str_sub(s, from, s.len); }

static bool is_space(uint32_t c) {
    if (c < 0x80) return c == ' ' || (c >= '\t' && c <= '\r');
    return c == 0x85 || c == 0xA0 || c == 0x1680 || (c >= 0x2000 && c <= 0x200A) || c == 0x2028 || c == 0x2029 ||
           c == 0x202F || c == 0x205F || c == 0x3000;
}

// The bytes of white space at the start of s, or 0.
static size_t space_at(Str s, size_t at) {
    size_t pos = at;
    return is_space(utf8_next(s, &pos)) ? pos - at : 0;
}

static Str trim_start(Str s) {
    size_t at = 0;
    for (size_t n = 1; n && at < s.len; at += n) n = space_at(s, at);
    return str_from_pos(s, at);
}

Str str_trim(Str s) {
    s = trim_start(s);
    while (s.len) {
        size_t at = s.len - 1;
        while (at > 0 && s.len - at < 4 && ((unsigned char)s.ptr[at] & 0xC0) == 0x80) at--;
        if (space_at(s, at) != s.len - at) break;
        s.len = at;
    }
    return s;
}

// Rust's is_ascii_whitespace: no vertical tab.
static bool is_ascii_space(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\f' || c == '\r'; }

Str str_trim_ascii(Str s) {
    size_t from = 0, to = s.len;
    while (from < to && is_ascii_space(s.ptr[from])) from++;
    while (to > from && is_ascii_space(s.ptr[to - 1])) to--;
    return str_sub(s, from, to);
}

bool str_cut(Str s, Str sep, Str *before, Str *after) {
    ptrdiff_t at = str_find(s, sep);
    if (at < 0) {
        *before = s;
        *after = STR_NONE;
        return false;
    }
    Str head = str_sub(s, 0, (size_t)at), tail = str_from_pos(s, (size_t)at + sep.len);
    *before = head;
    *after = tail;
    return true;
}

bool str_next_line(Str *rest, Str *line) {
    if (!rest->len) return false;
    ptrdiff_t at = str_find_char(*rest, '\n');
    if (at < 0) {
        *line = *rest;
        *rest = str_from_pos(*rest, rest->len);
        return true;
    }
    size_t end = (size_t)at;
    if (end && rest->ptr[end - 1] == '\r') end--;
    *line = str_sub(*rest, 0, end);
    *rest = str_from_pos(*rest, (size_t)at + 1);
    return true;
}

bool str_next_split(Str *rest, char sep, Str *part) {
    if (!rest->ptr) return false;
    ptrdiff_t at = str_find_char(*rest, sep);
    if (at < 0) {
        *part = *rest;
        *rest = STR_NONE;
        return true;
    }
    *part = str_sub(*rest, 0, (size_t)at);
    *rest = str_from_pos(*rest, (size_t)at + 1);
    return true;
}

bool str_next_word(Str *rest, Str *word) {
    Str s = trim_start(*rest);
    if (!s.len) {
        *rest = s;
        return false;
    }
    size_t end = 0;
    while (end < s.len && !space_at(s, end)) utf8_next(s, &end);
    *word = str_sub(s, 0, end);
    *rest = str_from_pos(s, end);
    return true;
}

Str str_dup(Arena *a, Str s) {
    if (!s.ptr) return s;
    char *p = arena_alloc(a, s.len + 1);
    if (s.len) memcpy(p, s.ptr, s.len);
    return (Str){p, s.len};
}

char *str_c(Arena *a, Str s) {
    char *p = arena_alloc(a, s.len + 1);
    if (s.len) memcpy(p, s.ptr, s.len);
    return p;
}

Str str_lower(Arena *a, Str s) {
    if (!s.ptr) return s;
    char *p = str_c(a, s);
    for (size_t i = 0; i < s.len; i++) p[i] = lower(p[i]);
    return (Str){p, s.len};
}

Str str_replace(Arena *a, Str s, Str from, Str to) {
    Buf b = {};
    if (!from.len) { // as Rust: `to` before every character and at the end
        size_t pos = 0;
        buf_str(&b, to);
        while (pos < s.len) {
            size_t start = pos;
            utf8_next(s, &pos);
            buf_str(&b, str_sub(s, start, pos));
            buf_str(&b, to);
        }
    } else {
        Str rest = s;
        for (ptrdiff_t at; (at = str_find(rest, from)) >= 0;) {
            buf_str(&b, str_sub(rest, 0, (size_t)at));
            buf_str(&b, to);
            rest = str_from_pos(rest, (size_t)at + from.len);
        }
        buf_str(&b, rest);
    }
    return buf_take(&b, a);
}

Str str_join(Arena *a, const Str *items, size_t count, Str sep) {
    Buf b = {};
    for (size_t i = 0; i < count; i++) {
        if (i) buf_str(&b, sep);
        buf_str(&b, items[i]);
    }
    return buf_take(&b, a);
}

Str str_vfmt(Arena *a, const char *fmt, va_list args) {
    va_list again;
    va_copy(again, args);
    int n = vsnprintf(nullptr, 0, fmt, args);
    if (n < 0) die("bad format: %s", fmt);
    char *p = arena_alloc(a, (size_t)n + 1);
    vsnprintf(p, (size_t)n + 1, fmt, again);
    va_end(again);
    return (Str){p, (size_t)n};
}

Str str_fmt(Arena *a, const char *fmt, ...) {
    va_list args;
    va_start(args, fmt);
    Str out = str_vfmt(a, fmt, args);
    va_end(args);
    return out;
}

// ---- UTF-8 ----------------------------------------------------------------------------------------------------------
// Decodes at p (n >= 1). Returns the bytes used; for invalid input *ok is false and they are the maximal invalid
// prefix.
static size_t decode(const unsigned char *p, size_t n, uint32_t *cp, bool *ok) {
    unsigned char c = p[0];
    *cp = 0xFFFD;
    *ok = false;
    if (c < 0x80) {
        *cp = c;
        *ok = true;
        return 1;
    }
    size_t need;
    unsigned char lo = 0x80, hi = 0xBF; // the range of the second byte
    uint32_t v;
    if (c >= 0xC2 && c <= 0xDF) {
        need = 2;
        v = c & 0x1F;
    } else if (c >= 0xE0 && c <= 0xEF) {
        need = 3;
        v = c & 0x0F;
        if (c == 0xE0) lo = 0xA0;
        if (c == 0xED) hi = 0x9F;
    } else if (c >= 0xF0 && c <= 0xF4) {
        need = 4;
        v = c & 0x07;
        if (c == 0xF0) lo = 0x90;
        if (c == 0xF4) hi = 0x8F;
    } else {
        return 1;
    }
    for (size_t i = 1; i < need; i++) {
        if (i >= n || p[i] < lo || p[i] > hi) return i;
        v = (v << 6) | (p[i] & 0x3F);
        lo = 0x80;
        hi = 0xBF;
    }
    *cp = v;
    *ok = true;
    return need;
}

uint32_t utf8_next(Str s, size_t *pos) {
    if (*pos >= s.len) return 0;
    uint32_t cp;
    bool ok;
    *pos += decode((const unsigned char *)s.ptr + *pos, s.len - *pos, &cp, &ok);
    return cp;
}

// The length of the valid UTF-8 at the start of s.
static size_t valid_prefix(Str s) {
    const unsigned char *p = (const unsigned char *)s.ptr;
    size_t at = 0;
    while (at < s.len) {
        uint64_t eight;
        if (s.len - at >= 8 && (memcpy(&eight, p + at, 8), !(eight & 0x8080808080808080u))) {
            at += 8;
            continue;
        }
        uint32_t cp;
        bool ok;
        size_t n = decode(p + at, s.len - at, &cp, &ok);
        if (!ok) break;
        at += n;
    }
    return at;
}

bool utf8_valid(Str s) { return valid_prefix(s) == s.len; }

size_t utf8_count(Str s) {
    size_t pos = 0, n = 0;
    for (; pos < s.len; n++) utf8_next(s, &pos);
    return n;
}

size_t utf8_encode(uint32_t cp, char out[4]) {
    if (cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) cp = 0xFFFD;
    if (cp < 0x80) {
        out[0] = (char)cp;
        return 1;
    }
    if (cp < 0x800) {
        out[0] = (char)(0xC0 | (cp >> 6));
        out[1] = (char)(0x80 | (cp & 0x3F));
        return 2;
    }
    if (cp < 0x10000) {
        out[0] = (char)(0xE0 | (cp >> 12));
        out[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[2] = (char)(0x80 | (cp & 0x3F));
        return 3;
    }
    out[0] = (char)(0xF0 | (cp >> 18));
    out[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
    out[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
    out[3] = (char)(0x80 | (cp & 0x3F));
    return 4;
}

Str utf8_lossy(Arena *a, Str bytes) {
    size_t good = valid_prefix(bytes);
    if (good == bytes.len) return bytes;
    Buf b = {};
    for (Str rest = bytes;;) {
        buf_str(&b, str_sub(rest, 0, good));
        if (good == rest.len) break;
        size_t pos = good;
        utf8_next(rest, &pos);
        buf_str(&b, S("\xEF\xBF\xBD"));
        rest = str_from_pos(rest, pos);
        good = valid_prefix(rest);
    }
    return buf_take(&b, a);
}

size_t utf8_floor(Str s, size_t at) {
    if (at >= s.len) return s.len;
    while (at > 0 && ((unsigned char)s.ptr[at] & 0xC0) == 0x80) at--;
    return at;
}

Str str_chars(Str s, size_t from, size_t count) {
    size_t start = 0;
    for (size_t i = 0; i < from && start < s.len; i++) utf8_next(s, &start);
    size_t end = start;
    for (size_t i = 0; i < count && end < s.len; i++) utf8_next(s, &end);
    return str_sub(s, start, end);
}

// ---- numbers from text ----------------------------------------------------------------------------------------------
static bool digit(char c) { return c >= '0' && c <= '9'; }

static bool parse_digits(Str s, uint64_t max, uint64_t *out) {
    if (!s.len) return false;
    uint64_t v = 0;
    for (size_t i = 0; i < s.len; i++) {
        if (!digit(s.ptr[i])) return false;
        uint64_t d = (uint64_t)(s.ptr[i] - '0');
        if (v > (max - d) / 10) return false;
        v = v * 10 + d;
    }
    *out = v;
    return true;
}

bool str_to_u64(Str s, uint64_t *out) {
    if (s.len && s.ptr[0] == '+') s = str_from_pos(s, 1);
    return parse_digits(s, UINT64_MAX, out);
}

bool str_to_i64(Str s, int64_t *out) {
    bool negative = s.len && s.ptr[0] == '-';
    if (s.len && (s.ptr[0] == '+' || negative)) s = str_from_pos(s, 1);
    uint64_t v;
    if (!parse_digits(s, (uint64_t)INT64_MAX + negative, &v)) return false;
    *out = negative ? (int64_t)(0 - v) : (int64_t)v;
    return true;
}

static locale_t c_locale;
static pthread_once_t c_locale_once = PTHREAD_ONCE_INIT;
static void c_locale_make(void) {
    c_locale = newlocale(LC_ALL_MASK, "C", (locale_t)0);
    if (!c_locale) die("cannot make the C locale");
}

// The grammar of Rust's f64::from_str.
static bool float_syntax(Str s) {
    size_t i = 0;
    if (i < s.len && (s.ptr[i] == '+' || s.ptr[i] == '-')) i++;
    Str rest = str_from_pos(s, i);
    if (str_eq_nocase(rest, S("inf")) || str_eq_nocase(rest, S("infinity")) || str_eq_nocase(rest, S("nan")))
        return true;
    size_t digits = 0;
    while (i < s.len && digit(s.ptr[i])) i++, digits++;
    if (i < s.len && s.ptr[i] == '.') {
        i++;
        while (i < s.len && digit(s.ptr[i])) i++, digits++;
    }
    if (!digits) return false;
    if (i < s.len && (s.ptr[i] == 'e' || s.ptr[i] == 'E')) {
        i++;
        if (i < s.len && (s.ptr[i] == '+' || s.ptr[i] == '-')) i++;
        size_t exp = 0;
        while (i < s.len && digit(s.ptr[i])) i++, exp++;
        if (!exp) return false;
    }
    return i == s.len;
}

static bool parse_float(Str s, double *d, float *f) {
    if (!float_syntax(s)) return false;
    pthread_once(&c_locale_once, c_locale_make);
    char small[128];
    char *copy = s.len < sizeof(small) ? small : xmalloc(s.len + 1);
    memcpy(copy, s.ptr, s.len);
    copy[s.len] = 0;
    if (d)
        *d = strtod_l(copy, nullptr, c_locale);
    else if (f)
        *f = strtof_l(copy, nullptr, c_locale);
    if (copy != small) free(copy);
    return true;
}

bool str_to_f64(Str s, double *out) { return parse_float(s, out, nullptr); }
bool str_to_f32(Str s, float *out) { return parse_float(s, nullptr, out); }

// ---- numbers to text ------------------------------------------------------------------------------------------------
// A decimal with n digits: d[0].d[1]... * 10^exp.
typedef struct Decimal {
    char d[24];
    int n, exp;
} Decimal;

// v rounded to n digits, as printf does it (exactly, ties to even).
static Decimal rounded(double v, int n) {
    char text[48];
    snprintf(text, sizeof(text), "%.*e", n - 1, v);
    Decimal out = {.n = 0};
    const char *p = text;
    for (; *p != 'e'; p++)
        if (digit(*p)) out.d[out.n++] = *p;
    out.exp = (int)strtol(p + 1, nullptr, 10);
    return out;
}

static bool reads_back(const Decimal *x, double v, bool is_f32) {
    char text[48];
    // Digits as an integer and an exponent: no decimal point, so the locale cannot matter.
    snprintf(text, sizeof(text), "%.*se%d", x->n, x->d, x->exp - x->n + 1);
    if (is_f32) return strtof(text, nullptr) == (float)v;
    return strtod(text, nullptr) == v;
}

// The neighbour of x with as many digits.
static Decimal step(Decimal x, bool up) {
    int i = x.n - 1;
    char wrap = up ? '9' : '0';
    while (i >= 0 && x.d[i] == wrap) x.d[i--] = up ? '0' : '9';
    if (i < 0) { // 999 up: 100, one exponent higher
        x.d[0] = '1';
        x.exp++;
    } else {
        x.d[i] = (char)(x.d[i] + (up ? 1 : -1));
        if (i == 0 && x.d[0] == '0') { // 100 down: 999, one exponent lower
            memset(x.d, '9', (size_t)x.n);
            x.exp--;
        }
    }
    return x;
}

// Whether v is exactly halfway between two decimals of n digits.
static bool halfway(double v, int n) {
    Decimal more = rounded(v, n + 1);
    if (more.d[n] != '5') return false;
    char text[800];
    snprintf(text, sizeof(text), "%.780e", v); // every digit a double can have
    const char *p = text;
    for (int seen = 0; *p != 'e'; p++) {
        if (!digit(*p)) continue;
        if (seen == n && *p != '5') return false;
        if (seen > n && *p != '0') return false;
        seen++;
    }
    return true;
}

// The nearest n-digit decimal that reads back as v, if there is one.
static bool candidate(double v, bool is_f32, bool ties_up, int n, Decimal *out) {
    Decimal near = rounded(v, n);
    char text[48];
    snprintf(text, sizeof(text), "%.*se%d", near.n, near.d, near.exp - near.n + 1);
    double as_read = strtod(text, nullptr);
    if (ties_up && halfway(v, n)) {        // printf rounds a tie to even
        Decimal below = rounded(v, n + 1); // the tie's digits without the final 5 are the lower one
        bool is_low = near.exp == below.exp && memcmp(near.d, below.d, (size_t)n) == 0;
        Decimal up = is_low ? step(near, true) : near;
        if (reads_back(&up, v, is_f32)) {
            *out = up;
            return true;
        }
    }
    if (reads_back(&near, v, is_f32)) {
        *out = near;
        return true;
    }
    // At a power of two the range below v is half as wide: the nearest can miss while the one on the other side fits.
    Decimal other = step(near, as_read < v);
    if (!reads_back(&other, v, is_f32)) return false;
    *out = other;
    return true;
}

// Short decimals, which most numbers here are, without printf. A decimal of up to 15 digits (6 for a float) is the only
// one of that length that reads back as its value, so the first one found is the answer.
static bool short_digits(double v, bool is_f32, Decimal *out) {
    static const double pow10[] = {1e0, 1e1, 1e2, 1e3, 1e4, 1e5, 1e6, 1e7, 1e8, 1e9, 1e10};
    double limit = is_f32 ? 1e6 : 1e15;
    for (int k = 0; k <= 10; k++) {
        double m = nearbyint(v * pow10[k]);
        if (m >= limit) return false;
        if (m == 0) continue;
        bool same = is_f32 ? (float)m / (float)pow10[k] == (float)v : m / pow10[k] == v;
        if (!same) continue;
        uint64_t u = (uint64_t)m;
        int zeros = 0;
        while (u % 10 == 0) u /= 10, zeros++;
        char rev[24];
        int n = 0;
        for (; u; u /= 10) rev[n++] = (char)('0' + u % 10);
        for (int i = 0; i < n; i++) out->d[i] = rev[n - 1 - i];
        out->n = n;
        out->exp = n - 1 + zeros - k;
        return true;
    }
    return false;
}

// The shortest decimal that reads back as |v|. Rust has two printers that agree except on an exact tie between two
// such: `Display` rounds it up, the JSON writer (serde_json's) to even.
static Decimal shortest(double v, bool is_f32, bool ties_up) {
    v = fabs(v);
    Decimal x = {.d = "0", .n = 1};
    if (v != 0 && !short_digits(v, is_f32, &x)) {
        // A length that works also works with a zero appended, so the shortest can be found by halving.
        int lo = 1, hi = is_f32 ? 9 : 17;
        while (lo < hi) {
            int mid = (lo + hi) / 2;
            Decimal t;
            if (candidate(v, is_f32, ties_up, mid, &t))
                hi = mid;
            else
                lo = mid + 1;
        }
        if (!candidate(v, is_f32, ties_up, lo, &x)) die("no digits for %a", v);
        while (x.n > 1 && x.d[x.n - 1] == '0') x.n--;
    }
    return x;
}

int float_digits(double v, bool is_f32, char digits[24], int *exp10) {
    if (!isfinite(v)) return 0;
    Decimal x = shortest(v, is_f32, false);
    memcpy(digits, x.d, (size_t)x.n);
    *exp10 = x.exp;
    return x.n;
}

static void buf_float(Buf *b, double v, bool is_f32) {
    if (isnan(v)) {
        buf_str(b, S("NaN"));
        return;
    }
    if (signbit(v)) buf_char(b, '-');
    if (isinf(v)) {
        buf_str(b, S("inf"));
        return;
    }
    Decimal x = shortest(v, is_f32, true);
    const char *d = x.d;
    int n = x.n, exp = x.exp;
    if (exp < 0) {
        buf_str(b, S("0."));
        for (int i = -1; i > exp; i--) buf_char(b, '0');
        buf_add(b, d, (size_t)n);
    } else if (exp >= n - 1) {
        buf_add(b, d, (size_t)n);
        for (int i = n - 1; i < exp; i++) buf_char(b, '0');
    } else {
        buf_add(b, d, (size_t)exp + 1);
        buf_char(b, '.');
        buf_add(b, d + exp + 1, (size_t)(n - exp - 1));
    }
}

void buf_f64(Buf *b, double v) { buf_float(b, v, false); }
void buf_f32(Buf *b, float v) { buf_float(b, (double)v, true); }
// NOLINTEND(bugprone-signed-bitwise)
