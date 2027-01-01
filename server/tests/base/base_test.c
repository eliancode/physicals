// Memory, strings, lists, maps, UTF-8 and numbers, as Rust's standard library treats them.
// NOLINTBEGIN(bugprone-signed-bitwise): the signed operands here are small non-negative constants and counters.
#include "test.h"
#include <math.h>

static void count(void *p) { ++*(int *)p; }

static int order[3], noted;
static void note(void *p) { order[noted++] = (int)(intptr_t)p; }

TEST(arena) {
    Arena *a = arena_new();
    unsigned char *last = nullptr;
    for (size_t size = 0; size < 200000; size = size * 3 + 1) {
        unsigned char *p = arena_alloc(a, size);
        REQUIRE(p && p != last && (uintptr_t)p % 16 == 0);
        for (size_t i = 0; i < size; i++) REQUIRE(p[i] == 0);
        memset(p, 0xAB, size);
        last = p;
    }
    for (int i = 0; i < 10000; i++) memset(arena_alloc(a, (size_t)i % 100), 1, (size_t)i % 100);
    CHECK(arena_used(a) > 100000);
    arena_defer(a, note, (void *)(intptr_t)1);
    arena_defer(a, note, (void *)(intptr_t)2);
    arena_reset(a);
    CHECK_INT(noted, 2);
    CHECK_INT(order[0], 2);
    CHECK_INT(order[1], 1);
    CHECK_INT(arena_used(a), 0);
    CHECK_STR(str_dup(a, S("again")), S("again"));
    int freed = 0;
    arena_defer(a, count, &freed);
    arena_free(a);
    CHECK_INT(freed, 1);
    arena_free(nullptr);
}

TEST(strings) {
    Arena *a = arena_new();
    CHECK(str_is_some(S("")) && !str_is_some(STR_NONE) && !str_is_some(str_from(nullptr)));
    CHECK(str_cmp(S("a"), S("ab")) < 0 && str_cmp(S("b"), S("ab")) > 0 && str_cmp(STR_NONE, S("")) == 0);
    CHECK(str_eq_nocase(S("AbC"), S("aBc")) && !str_eq_nocase(S("@"), S("`")));
    CHECK(str_starts(S("abc"), S("ab")) && str_starts(STR_NONE, STR_NONE) && !str_starts(S("a"), S("ab")));
    CHECK(str_ends(S("abc"), S("bc")) && !str_ends(S("abc"), S("ab")));
    CHECK_INT(str_find(S("abcabc"), S("ca")), 2);
    CHECK_INT(str_find(S("abc"), S("x")), -1);
    CHECK_INT(str_find(STR_NONE, S("")), 0);
    CHECK_INT(str_find_char(S("abab"), 'b'), 1);
    CHECK_INT(str_rfind_char(S("abab"), 'b'), 3);
    CHECK_INT(str_rfind_char(STR_NONE, 'b'), -1);
    CHECK_STR(str_sub(S("abc"), 1, 99), S("bc"));
    CHECK_STR(str_sub(S("abc"), 9, 1), S(""));
    CHECK_STR(str_trim(S("\t\v \xC2\xA0\xE3\x80\x80x y\xE2\x80\xA8\r\n")), S("x y"));
    CHECK_STR(str_trim(S("\xE2\x80\x8B")), S("\xE2\x80\x8B")); // zero width space is not white space
    CHECK_STR(str_trim(S("a\x80")), S("a\x80"));
    CHECK_STR(str_trim(S("  ")), S(""));
    CHECK_STR(str_trim_ascii(S(" \f\va\v ")), S("\va\v"));
    Str before, after;
    CHECK(str_cut(S("k=v=w"), S("="), &before, &after));
    CHECK_STR(before, S("k"));
    CHECK_STR(after, S("v=w"));
    CHECK(!str_cut(S("k"), S("="), &before, &after));
    CHECK_STR(before, S("k"));
    CHECK_STR(after, STR_NONE);

    Str rest = S("a\r\n\nb\r"), line;
    CHECK(str_next_line(&rest, &line));
    CHECK_STR(line, S("a"));
    CHECK(str_next_line(&rest, &line));
    CHECK_STR(line, S(""));
    CHECK(str_next_line(&rest, &line));
    CHECK_STR(line, S("b\r"));
    CHECK(!str_next_line(&rest, &line));

    rest = S(",a,");
    const char *parts[] = {"", "a", ""};
    size_t n = 0;
    for (Str part; str_next_split(&rest, ',', &part); n++) CHECK_STR(part, str_from(parts[n]));
    CHECK_INT(n, 3);
    rest = S("");
    for (n = 0; str_next_split(&rest, ',', &line); n++) {}
    CHECK_INT(n, 1);

    rest = S("  one\xC2\x85two  ");
    CHECK(str_next_word(&rest, &line));
    CHECK_STR(line, S("one"));
    CHECK(str_next_word(&rest, &line));
    CHECK_STR(line, S("two"));
    CHECK(!str_next_word(&rest, &line));

    CHECK_STR(str_dup(a, STR_NONE), STR_NONE);
    CHECK_INT(str_dup(a, S("ab")).ptr[2], 0);
    CHECK_STR(str_lower(a, S("AbÄ")), S("abÄ"));
    CHECK_STR(str_replace(a, S("aaa"), S("aa"), S("b")), S("ba"));
    CHECK_STR(str_replace(a, S("aé"), S(""), S("-")), S("-a-é-"));
    CHECK_STR(str_replace(a, S("abc"), S("abc"), S("")), S(""));
    Str items[] = {S("a"), S("b"), S("c")};
    CHECK_STR(str_join(a, items, 3, S(", ")), S("a, b, c"));
    CHECK_STR(str_join(a, items, 0, S(", ")), S(""));
    CHECK_STR(str_fmt(a, "%d-%.*s", 4, STR_ARG(S("xy"))), S("4-xy"));
    arena_free(a);
}

TEST(utf8) {
    Arena *a = arena_new();
    // Input and what String::from_utf8_lossy makes of it.
    struct {
        Str in, out;
    } cases[] = {
        {S("plain ascii, long enough"), S("plain ascii, long enough")},
        {S("\xF0\x9F\x96\xA8"), S("\xF0\x9F\x96\xA8")},
        {S("\x80"), S("\uFFFD")},
        {S("\xC0\xAF"), S("\uFFFD\uFFFD")},
        {S("\xE0\x80\x80"), S("\uFFFD\uFFFD\uFFFD")},
        {S("\xED\xA0\x80"), S("\uFFFD\uFFFD\uFFFD")},
        {S("\xF4\x90\x80\x80"), S("\uFFFD\uFFFD\uFFFD\uFFFD")},
        {S("\xF0\x9F\x96"), S("\uFFFD")},
        {S("\xF0\x9F\x96z"), S("\uFFFDz")},
        {S("\xE2\x82 \xC2"), S("\uFFFD \uFFFD")},
        {S("abcdefgh\xFFijk"), S("abcdefgh\uFFFDijk")},
    };
    for (size_t i = 0; i < COUNT_OF(cases); i++) {
        CHECK_STR(utf8_lossy(a, cases[i].in), cases[i].out);
        CHECK_INT(utf8_valid(cases[i].in), str_eq(cases[i].in, cases[i].out));
    }
    CHECK(utf8_lossy(a, cases[0].in).ptr == cases[0].in.ptr);
    for (uint32_t cp = 0; cp <= 0x10FFFF; cp++) {
        if (cp >= 0xD800 && cp <= 0xDFFF) continue;
        char out[4];
        Str s = {out, utf8_encode(cp, out)};
        size_t pos = 0;
        if (utf8_next(s, &pos) != cp || pos != s.len || !utf8_valid(s)) {
            CHECK_FAILED("code point %x", cp);
            break;
        }
    }
    Str s = S("a€b");
    CHECK_INT(utf8_count(s), 3);
    CHECK_INT(utf8_floor(s, 2), 1);
    CHECK_INT(utf8_floor(s, 4), 4);
    CHECK_INT(utf8_floor(s, 99), 5);
    CHECK_STR(str_chars(s, 1, 1), S("€"));
    CHECK_STR(str_chars(s, 1, 99), S("€b"));
    CHECK_STR(str_chars(s, 9, 1), S(""));

    // Random bytes: every read stays inside and the lossy result is valid.
    uint32_t x = 1;
    for (int i = 0; i < 20000; i++) {
        unsigned char raw[24];
        size_t len = (size_t)i % sizeof(raw);
        for (size_t k = 0; k < len; k++) x = x * 1103515245 + 12345, raw[k] = (x >> 16) & 1 ? (x >> 8) | 0x80 : x >> 8;
        arena_reset(a);
        Str in = {arena_copy(a, raw, len), len};
        CHECK(utf8_valid(utf8_lossy(a, in)));
        str_trim(in);
        for (Str rest = in, word; str_next_word(&rest, &word);) {}
    }
    arena_free(a);
}

TEST(integers) {
    int64_t i;
    uint64_t u;
    CHECK(str_to_i64(S("-9223372036854775808"), &i) && i == INT64_MIN);
    CHECK(str_to_i64(S("+9223372036854775807"), &i) && i == INT64_MAX);
    CHECK(str_to_i64(S("-0"), &i) && i == 0);
    CHECK(str_to_u64(S("+18446744073709551615"), &u) && u == UINT64_MAX);
    CHECK(str_to_u64(S("007"), &u) && u == 7);
    const char *bad_i[] = {"",    "+",  "-", " 1", "1 ", "0x1", "9223372036854775808", "-9223372036854775809",
                           "++1", "1.0"};
    for (size_t k = 0; k < COUNT_OF(bad_i); k++) CHECK(!str_to_i64(str_from(bad_i[k]), &i));
    CHECK(!str_to_u64(S("-0"), &u));
    CHECK(!str_to_u64(S("18446744073709551616"), &u));
}

TEST(floats_from_text) {
    double d;
    float f;
    const char *good[] = {"1", "-1.5", "+.5", "5.", "1e5", "1E-5", "inf", "-Infinity", "NaN", "-nan", "1e999", "0.0"};
    const char *bad[] = {"",    ".",    "+",   "e5",  "1e",    "1e+",    " 1",  "1 ",       "0x10",
                         "1_0", "infi", "1,5", "--1", "1.2.3", "nan(1)", ".e1", "Infinityx"};
    for (size_t k = 0; k < COUNT_OF(good); k++) CHECK(str_to_f64(str_from(good[k]), &d));
    for (size_t k = 0; k < COUNT_OF(bad); k++) {
        CHECK(!str_to_f64(str_from(bad[k]), &d));
        CHECK(!str_to_f32(str_from(bad[k]), &f));
    }
    CHECK(str_to_f64((Str){"12345", 2}, &d) && d == 12);
    CHECK(str_to_f64(S("2.4703282292062327e-324"), &d) && d == 0);
    CHECK(str_to_f64(S("9007199254740993"), &d) && d == 9007199254740992.0);
    // Just above the middle of two floats: rounding through a double would give the lower one.
    CHECK(str_to_f32(S("1.000000059604644775390625000001"), &f) && f == 0x1.000002p0f);
    Buf b = {};
    buf_str(&b, S("0."));
    for (int k = 0; k < 500; k++) buf_char(&b, '0');
    buf_str(&b, S("1e501"));
    CHECK(str_to_f64(buf_view(&b), &d) && d == 1);
    buf_free(&b);
}

static Str shown(Arena *a, double v, bool is_f32) {
    Buf b = {};
    if (is_f32)
        buf_f32(&b, (float)v);
    else
        buf_f64(&b, v);
    return buf_take(&b, a);
}

TEST(floats_to_text) {
    Arena *a = arena_new();
    // What Rust's `{}` prints.
    struct {
        double v;
        const char *want;
    } f64[] = {
        {0.0, "0"},
        {-0.0, "-0"},
        {1.0, "1"},
        {-1.5, "-1.5"},
        {0.1, "0.1"},
        {100, "100"},
        {1e21, "1000000000000000000000"},
        {1e-7, "0.0000001"},
        {0.30000000000000004, "0.30000000000000004"},
        {(double)NAN, "NaN"},
        {(double)INFINITY, "inf"},
        {-(double)INFINITY, "-inf"},
        {9007199254740992.0, "9007199254740992"},
        {123.456, "123.456"},
        {1.0 / 3, "0.3333333333333333"},
    };
    for (size_t i = 0; i < COUNT_OF(f64); i++) CHECK_STR(shown(a, f64[i].v, false), str_from(f64[i].want));
    CHECK_STR(shown(a, 0.4, true), S("0.4"));
    CHECK_STR(shown(a, 219.8, true), S("219.8"));
    CHECK_STR(shown(a, 16777216, true), S("16777216"));
    CHECK_STR(shown(a, (double)3.4028235e38f, true), S("340282350000000000000000000000000000000"));
    // An exact tie: Rust's Display rounds up, the JSON digits go to even.
    CHECK_STR(shown(a, -87.766021728515625, false), S("-87.76602172851563"));
    char digits[24];
    int exp10;
    CHECK_INT(float_digits(-87.766021728515625, false, digits, &exp10), 16);
    CHECK_STR(((Str){digits, 16}), S("8776602172851562"));
    CHECK_INT(shown(a, 5e-324, false).len, 2 + 323 + 1);
    arena_free(a);
}

static double from_bits(uint64_t bits, bool is_f32) {
    if (!is_f32) {
        double d;
        memcpy(&d, &bits, 8);
        return d;
    }
    uint32_t low = (uint32_t)bits;
    float f;
    memcpy(&f, &low, 4);
    return (double)f;
}

// "-1.25e-7" to the digits "125" and the exponent -7.
static int decimal(Str text, char digits[40], int *exp10) {
    int n = 0, point = -1, first = -1, seen = 0, exp = 0;
    for (size_t i = 0; i < text.len; i++) {
        char c = text.ptr[i];
        if (c == '.') point = seen;
        if (c == 'e') {
            exp = (int)strtol(text.ptr + i + 1, nullptr, 10);
            break;
        }
        if (c < '0' || c > '9') continue;
        if (c != '0' && first < 0) first = seen;
        if (first >= 0 && n < 40) digits[n++] = c;
        seen++;
    }
    if (point < 0) point = seen;
    while (n > 0 && digits[n - 1] == '0') n--;
    if (first < 0) {
        digits[0] = '0';
        *exp10 = 0;
        return 1;
    }
    *exp10 = point - first - 1 + exp;
    return n;
}

static void golden_floats(const char *file, bool is_f32) {
    Arena *a = arena_new();
    Str rest = golden_read(a, file), line;
    int lines = 0;
    while (str_next_line(&rest, &line)) {
        // ["bits","direct","through Value"]
        Str field[7];
        Str cut = line;
        for (int i = 0; i < 7; i++) REQUIRE(str_next_split(&cut, '"', &field[i]));
        uint64_t bits = strtoull(str_c(a, field[1]), nullptr, 16);
        double v = from_bits(bits, is_f32);
        for (int through_value = 0; through_value < 2; through_value++) {
            Str want = field[3 + 2 * through_value];
            if (str_eq(want, S("null")) || want.len == 0) continue;
            char got[24], expected[40];
            int got_exp, want_exp;
            int n = float_digits(v, is_f32 && !through_value, got, &got_exp);
            int m = decimal(str_dup(a, want), expected, &want_exp);
            test_checks++;
            if (n != m || memcmp(got, expected, (size_t)n) != 0 || got_exp != want_exp)
                CHECK_FAILED("%.*s: got %.*se%d, want %.*s", STR_ARG(field[1]), n, got, got_exp, STR_ARG(want));
        }
        lines++;
    }
    CHECK(lines > 500);
    arena_free(a);
}

TEST(golden_f64) { golden_floats("types/f64.jsonl", false); }
TEST(golden_f32) { golden_floats("types/f32.jsonl", true); }

// The simple definition to hold the fast one against: the first precision at which either neighbour reads back.
static bool simple_at(double v, bool is_f32, int p, char *digits, int *exp10) {
    char text[64], nearest[64];
    snprintf(nearest, sizeof(nearest), "%.*e", p - 1, v);
    double parsed = strtod(nearest, nullptr);
    bool reads = is_f32 ? strtof(nearest, nullptr) == (float)v : parsed == v;
    if (reads) {
        *exp10 = 0;
        decimal(str_from(nearest), digits, exp10);
        return true;
    }
    // One unit towards v, written as integer digits and an exponent.
    char *e = strchr(nearest, 'e');
    uint64_t m = 0;
    for (char *c = nearest; c < e; c++)
        if (*c != '.') m = m * 10 + (uint64_t)(*c - '0');
    int exp = (int)strtol(e + 1, nullptr, 10) - (p - 1);
    m = parsed < v ? m + 1 : m - 1;
    snprintf(text, sizeof(text), "%llue%d", (unsigned long long)m, exp);
    if (is_f32 ? strtof(text, nullptr) != (float)v : strtod(text, nullptr) != v) return false;
    decimal(str_from(text), digits, exp10);
    return true;
}

static void against_simple(double v, bool is_f32) {
    if (!isfinite(v) || v == 0) return;
    v = fabs(v);
    char got[24], want[40] = {};
    int got_exp, want_exp = 0, p = 1;
    int n = float_digits(v, is_f32, got, &got_exp);
    while (p <= 17 && !simple_at(v, is_f32, p, want, &want_exp)) p++;
    int m = p;
    while (m > 1 && want[m - 1] == '0') m--;
    char text[64];
    snprintf(text, sizeof(text), "%.*se%d", n, got, got_exp - n + 1);
    test_checks++;
    bool reads = is_f32 ? strtof(text, nullptr) == (float)v : strtod(text, nullptr) == v;
    if (!reads || n > m)
        CHECK_FAILED("%a (f32 %d): %s is wrong or longer than %d digits", v, is_f32, text, m);
    else if (n == m && got_exp == want_exp && memcmp(got, want, (size_t)n) != 0)
        CHECK_FAILED("%a (f32 %d): got %.*s, want %.*s", v, is_f32, n, got, n, want);
}

TEST(floats_random) {
    uint64_t x = 0x9E3779B97F4A7C15u;
    for (int i = 0; i < 40000; i++) {
        x ^= x << 13, x ^= x >> 7, x ^= x << 17;
        against_simple(from_bits(x, false), false);
        against_simple(from_bits(x, true), true);
        // Short decimals, which take the fast path.
        double short_one = (double)(x % 100000000u) / (double[]){1, 10, 100, 1000, 1e4, 1e5, 1e6, 1e9}[x >> 61];
        against_simple(short_one, false);
        against_simple((double)(float)short_one, true);
    }
    // Every power of two and its neighbours, where the range around a value is lopsided.
    for (int e = -1074; e <= 1023; e++)
        for (int k = -1; k <= 1; k++) {
            double p = ldexp(1, e);
            against_simple(k ? nextafter(p, k > 0 ? (double)INFINITY : 0) : p, false);
        }
    for (int e = -149; e <= 127; e++)
        for (int k = -1; k <= 1; k++) {
            float p = ldexpf(1, e);
            against_simple((double)(k ? nextafterf(p, k > 0 ? INFINITY : 0) : p), true);
        }
}

TEST(buffer) {
    Arena *a = arena_new();
    Buf b = {};
    CHECK_STR(buf_view(&b), S(""));
    CHECK_STR(buf_take(&b, a), S(""));
    buf_add(&b, nullptr, 0);
    for (int i = 0; i < 1000; i++) buf_fmt(&b, "%03d", i);
    CHECK_INT(b.len, 3000);
    CHECK(str_ends(buf_view(&b), S("998999")));
    Str taken = buf_take(&b, a);
    CHECK_INT(taken.len, 3000);
    CHECK(!b.ptr && !b.len);
    buf_free(&b);
    arena_free(a);
}

TEST(lists_and_maps) {
    Arena *a = arena_new();
    LIST(int) l = {};
    for (int i = 0; i < 1000; i++) list_push(a, &l, i);
    list_remove(&l, 0);
    list_remove(&l, l.len - 1);
    list_remove(&l, 5000);
    CHECK_INT(l.len, 998);
    int sum = 0;
    list_for(int, it, &l) sum += *it;
    CHECK_INT(sum, 999 * 1000 / 2 - 999);

    StrList names = {};
    list_push(a, &names, S("x"));
    CHECK(strlist_has(&names, S("x")) && !strlist_has(&names, S("y")));

    StrMap m = {};
    const char *keys[] = {"b", "d", "a", "c", "", "ab"};
    for (size_t i = 0; i < COUNT_OF(keys); i++) strmap_set(a, &m, str_from(keys[i]), str_from(keys[i]));
    strmap_set(a, &m, S("c"), S("new"));
    CHECK_INT(m.len, 6);
    for (size_t i = 1; i < m.len; i++) CHECK(str_cmp(m.items[i - 1].key, m.items[i].key) < 0);
    CHECK_STR(strmap_get(&m, S("c")), S("new"));
    CHECK_STR(strmap_get(&m, S("ab")), S("ab"));
    CHECK_STR(strmap_get(&m, S("zz")), STR_NONE);

    Index *ix = index_new(a, 0);
    size_t v = 0;
    for (size_t i = 0; i < 5000; i++) CHECK(index_put(ix, str_fmt(a, "key-%zu", i), i));
    CHECK(!index_put(ix, S("key-7"), 99));
    for (size_t i = 0; i < 5000; i++) CHECK(index_get(ix, str_fmt(a, "key-%zu", i), &v) && v == i);
    CHECK(!index_get(ix, S("key-5000"), &v));
    CHECK(index_put(ix, STR_NONE, 1) && index_get(ix, S(""), &v) && v == 1);
    arena_free(a);
}

TEST(errors) {
    Arena *a = arena_new();
    Err err = {};
    CHECK(!fail(a, &err, 3, "no %s", "luck"));
    CHECK_INT(err.kind, 3);
    CHECK_STR(err.msg, S("no luck"));
    CHECK(!fail(a, &err, 4, "because: %.*s", STR_ARG(err.msg)));
    CHECK_STR(err.msg, S("because: no luck"));
    CHECK(!fail(a, nullptr, 0, "unused"));
    CHECK_STR(os_error(a, 2), S("No such file or directory (os error 2)"));
    arena_free(a);
}

TEST_MAIN
// NOLINTEND(bugprone-signed-bitwise)
