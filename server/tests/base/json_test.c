// base/json.h against what serde_json did (tests/golden/types), and against itself on damaged input.
#include "test.h"

#include <math.h>

static Str unhex(Arena *a, Str hex) {
    Buf b = {};
    for (size_t i = 0; i + 1 < hex.len; i += 2) {
        char pair[3] = {hex.ptr[i], hex.ptr[i + 1]};
        buf_char(&b, (char)strtoul(pair, nullptr, 16));
    }
    return buf_take(&b, a);
}

static uint64_t hex_number(Str s) { return strtoull(s.ptr, nullptr, 16); }

static Str written_f64(Arena *a, double v) {
    Buf b = {};
    JsonWriter w = jw_text(&b);
    jw_f64(&w, v);
    return buf_take(&b, a);
}

static Str written_f32(Arena *a, float v, bool widened) {
    Buf b = {};
    JsonWriter w = widened ? jw_text_widened(&b) : jw_text(&b);
    jw_f32(&w, v);
    return buf_take(&b, a);
}

TEST(golden_f64) {
    Arena *a = arena_new();
    Json v;
    for (Str rest = golden_read(a, "types/f64.jsonl"); golden_line(a, &rest, &v);) {
        uint64_t bits = hex_number(json_str(json_at(&v, 0)));
        double f;
        memcpy(&f, &bits, 8);
        CHECK_STR(written_f64(a, f), json_str(json_at(&v, 1)));
        Json tree = json_from_f64(f);
        CHECK_STR(json_text(a, &tree), json_str(json_at(&v, 2)));
    }
    arena_free(a);
}

TEST(golden_f32) {
    Arena *a = arena_new();
    Json v;
    for (Str rest = golden_read(a, "types/f32.jsonl"); golden_line(a, &rest, &v);) {
        uint32_t bits = (uint32_t)hex_number(json_str(json_at(&v, 0)));
        float f;
        memcpy(&f, &bits, 4);
        CHECK_STR(written_f32(a, f, false), json_str(json_at(&v, 1)));
        CHECK_STR(written_f32(a, f, true), json_str(json_at(&v, 2)));
        JsonWriter w = jw_tree(a);
        jw_f32(&w, f);
        CHECK_STR(json_text(a, &w.root), json_str(json_at(&v, 2)));
    }
    arena_free(a);
}

// Is there a number with this many significant digits that reads back as x?
static bool fits_in(double x, int digits, bool single) {
    char text[64];
    snprintf(text, sizeof(text), "%.*e", digits - 1, x);
    char *e = strchr(text, 'e');
    int exp10 = atoi(e + 1);
    *e = '\0';
    long long mantissa = 0;
    for (char *c = text; *c; c++)
        if (*c >= '0' && *c <= '9') mantissa = mantissa * 10 + (*c - '0');
    if (text[0] == '-') mantissa = -mantissa;
    for (int step = -1; step <= 1; step++) {
        char candidate[64];
        snprintf(candidate, sizeof(candidate), "%llde%d", mantissa + step, exp10 - (digits - 1));
        if (single ? strtof(candidate, nullptr) == (float)x : strtod(candidate, nullptr) == x) return true;
    }
    return false;
}

static int significant_digits(Str text) {
    int n = 0, zeros = 0;
    for (size_t i = 0; i < text.len && text.ptr[i] != 'e'; i++) {
        char c = text.ptr[i];
        if (c < '0' || c > '9' || (c == '0' && n == 0)) continue;
        n++;
        zeros = c == '0' ? zeros + 1 : 0;
    }
    return n - zeros;
}

static uint64_t seed = 0x9e3779b97f4a7c15ULL;
static uint64_t next_random(void) {
    seed ^= seed << 13;
    seed ^= seed >> 7;
    seed ^= seed << 17;
    return seed;
}

static void check_shortest(Arena *a, double x, bool single) {
    if (!isfinite(x) || x == 0) return;
    Str text = single ? written_f32(a, (float)x, false) : written_f64(a, x);
    const char *c = str_c(a, text);
    test_checks++;
    if (single ? strtof(c, nullptr) != (float)x : strtod(c, nullptr) != x)
        CHECK_FAILED("%a printed as %s does not read back", x, c);
    int n = significant_digits(text);
    if (n > 1 && fits_in(x, n - 1, single)) CHECK_FAILED("%a printed as %s: not the shortest", x, c);
}

TEST(floats_are_the_shortest) {
    Arena *a = arena_new();
    for (int i = 0; i < 100000; i++) {
        uint64_t bits = next_random();
        double d;
        float f;
        memcpy(&d, &bits, 8);
        uint32_t low = (uint32_t)bits;
        memcpy(&f, &low, 4);
        check_shortest(a, d, false);
        check_shortest(a, f, true);
        if (i % 1000 == 0) arena_reset(a);
    }
    for (int e = 0; e < 2047; e++) // powers of two and their neighbours, where the interval is lopsided
        for (int off = -2; off <= 2; off++) {
            uint64_t bits = ((uint64_t)e << 52) + (uint64_t)(int64_t)off;
            double d;
            memcpy(&d, &bits, 8);
            check_shortest(a, d, false);
        }
    for (int e = 0; e < 255; e++)
        for (int off = -2; off <= 2; off++) {
            uint32_t bits = ((uint32_t)e << 23) + (uint32_t)off;
            float f;
            memcpy(&f, &bits, 4);
            check_shortest(a, f, true);
        }
    arena_free(a);
}

TEST(golden_integers) {
    Arena *a = arena_new();
    Json v, parsed;
    Err err = {};
    for (Str rest = golden_read(a, "types/integers.jsonl"); golden_line(a, &rest, &v);) {
        REQUIRE(json_parse(a, json_str(json_at(&v, 0)), &parsed, &err));
        CHECK_STR(json_text(a, &parsed), json_str(json_at(&v, 1)));
    }
    arena_free(a);
}

TEST(golden_number_parse) {
    Arena *a = arena_new();
    Json v, parsed;
    for (Str rest = golden_read(a, "types/number_parse.jsonl"); golden_line(a, &rest, &v);) {
        Str input = json_str(json_get(&v, "input")), error = json_str(json_get(&v, "error"));
        Err err = {};
        double d = 0;
        float f = 0;
        if (str_is_some(error)) {
            CHECK(!json_parse(a, input, &parsed, &err));
            CHECK_STR(err.msg, error);
            CHECK(!type_parse(a, &T_F64, input, &d, &err));
            CHECK_STR(err.msg, error);
            continue;
        }
        REQUIRE(json_parse(a, input, &parsed, &err));
        CHECK_STR(json_text(a, &parsed), json_str(json_get(&v, "value")));
        REQUIRE(type_parse(a, &T_F64, input, &d, &err));
        REQUIRE(type_parse(a, &T_F32, input, &f, &err));
        uint64_t bits;
        uint32_t bits32;
        memcpy(&bits, &d, 8);
        memcpy(&bits32, &f, 4);
        CHECK(bits == hex_number(json_str(json_get(&v, "f64_bits"))));
        CHECK(bits32 == hex_number(json_str(json_get(&v, "f32_bits"))));
    }
    arena_free(a);
}

TEST(golden_strings_encode) {
    Arena *a = arena_new();
    Json v;
    for (Str rest = golden_read(a, "types/strings_encode.jsonl"); golden_line(a, &rest, &v);) {
        Str text = unhex(a, json_str(json_get(&v, "utf8_hex"))), want = json_str(json_get(&v, "encoded"));
        Json s = json_from_str(str_is_some(text) ? text : S(""));
        CHECK_STR(json_text(a, &s), want);
        Json back;
        Err err = {};
        REQUIRE(json_parse(a, want, &back, &err));
        CHECK(str_eq(back.s, text));
    }
    arena_free(a);
}

TEST(golden_strings_decode) {
    Arena *a = arena_new();
    Json v;
    for (Str rest = golden_read(a, "types/strings_decode.jsonl"); golden_line(a, &rest, &v);) {
        Str input = unhex(a, json_str(json_get(&v, "input_hex")));
        Json parsed;
        Str typed;
        Err err = {};
        bool ok = json_parse(a, input, &parsed, &err);
        if (str_is_some(json_str(json_get(&v, "value_error")))) {
            CHECK(!ok);
            CHECK_STR(err.msg, json_str(json_get(&v, "value_error")));
        } else {
            REQUIRE(ok);
            CHECK_STR(json_text(a, &parsed), json_str(json_get(&v, "value")));
        }
        ok = type_parse(a, &T_STR, input, &typed, &err);
        if (str_is_some(json_str(json_get(&v, "string_error")))) {
            CHECK(!ok);
            CHECK_STR(err.msg, json_str(json_get(&v, "string_error")));
        } else {
            REQUIRE(ok);
            CHECK(str_eq(typed, unhex(a, json_str(json_get(&v, "string_hex")))));
        }
    }
    arena_free(a);
}

TEST(golden_parse_errors) {
    Arena *a = arena_new();
    Json v;
    // The golden file itself holds nesting at the limit only inside strings, so reading it is safe.
    for (Str rest = golden_read(a, "types/parse_errors.jsonl"); golden_line(a, &rest, &v);) {
        Str input = json_str(json_get(&v, "input"));
        if (!str_is_some(input)) input = unhex(a, json_str(json_get(&v, "input_hex")));
        Json parsed;
        Err err = {};
        bool ok = json_parse(a, input, &parsed, &err);
        CHECK(ok == json_bool(json_get(&v, "ok"), false));
        if (ok) {
            CHECK_STR(json_text(a, &parsed), json_str(json_get(&v, "output")));
            continue;
        }
        CHECK_STR(err.msg, json_str(json_get(&v, "error")));
        int64_t line = 0, column = 0;
        json_i64(json_get(&v, "line"), &line);
        json_i64(json_get(&v, "column"), &column);
        Str tail = str_fmt(a, " at line %lld column %lld", (long long)line, (long long)column);
        CHECK(str_ends(err.msg, tail));
    }
    arena_free(a);
}

TEST(tree) {
    Arena *a = arena_new();
    Json o = json_const(a, "{\"b\":1,\"a\":{\"list\":[true,{\"x\":\"y\"}]},\"c\":2.5,\"b\":3}");
    CHECK_STR(json_text(a, &o), S("{\"b\":3,\"a\":{\"list\":[true,{\"x\":\"y\"}]},\"c\":2.5}"));
    CHECK_STR(json_str(json_path(&o, "a.list.1.x")), S("y"));
    CHECK(json_path(&o, "a.list.2.x") == nullptr);
    CHECK(json_path(&o, "a.list.one") == nullptr);
    CHECK(json_get(nullptr, "a") == nullptr);
    CHECK(!str_is_some(json_str(json_get(&o, "b"))));
    CHECK_INT(json_len(&o), 3);
    CHECK_INT(json_get(&o, "b")->end > 0, 1);
    int64_t i;
    uint64_t u;
    double d;
    CHECK(json_i64(json_get(&o, "b"), &i) && i == 3);
    CHECK(!json_i64(json_get(&o, "c"), &i));
    CHECK(json_f64(json_get(&o, "c"), &d) && d == 2.5);
    Json big = json_from_u64(UINT64_MAX), neg = json_from_i64(-1);
    CHECK(json_u64(&big, &u) && u == UINT64_MAX);
    CHECK(!json_i64(&big, &i));
    CHECK(!json_u64(&neg, &u));
    CHECK(json_from_f64(NAN).type == J_NULL);
    CHECK(json_from_str(STR_NONE).type == J_NULL);

    Json copy = json_copy(a, &o);
    CHECK(json_eq(&copy, &o));
    json_set(a, &copy, "b", json_from_i64(4));
    CHECK(!json_eq(&copy, &o));
    json_set(a, &copy, "b", json_from_i64(3));
    Json other = json_const(a, "{\"c\":2.5,\"b\":3,\"a\":{\"list\":[true,{\"x\":\"y\"}]}}");
    CHECK(json_eq(&o, &other));
    Json one = json_const(a, "1"), real = json_const(a, "1.0");
    CHECK(!json_eq(&one, &real));
    json_set(a, &copy, "d", json_arr());
    Json *list = json_set(a, &copy, "d", json_arr());
    for (int k = 0; k < 100; k++) json_push(a, list, json_from_i64(k));
    CHECK_INT(json_len(json_get(&copy, "d")), 100);
    // Parsed containers can grow like built ones.
    Json parsed = json_const(a, "[1,2]");
    list_push(a, &parsed.arr, json_from_i64(3));
    CHECK_STR(json_text(a, &parsed), S("[1,2,3]"));
    json_push(a, &parsed, json_null());
    CHECK_STR(json_text(a, &parsed), S("[1,2,3,null]"));
    // As serde_json's Map::remove: the last key takes the place of the removed one.
    Json m = json_const(a, "{\"a\":1,\"b\":2,\"c\":3,\"d\":4}");
    json_remove(&m, "b");
    json_remove(&m, "nothing");
    CHECK_STR(json_text(a, &m), S("{\"a\":1,\"d\":4,\"c\":3}"));
    arena_free(a);
}

static void write_sample(JsonWriter *w) {
    jw_obj(w);
    jw_key(w, S("a"));
    jw_arr(w);
    jw_i64(w, -1);
    jw_u64(w, 2);
    jw_bool(w, false);
    jw_null(w);
    jw_str(w, STR_NONE);
    jw_str(w, S(""));
    jw_arr_end(w);
    jw_key(w, S("e"));
    jw_obj(w);
    jw_obj_end(w);
    jw_key(w, S("f"));
    jw_arr(w);
    jw_arr_end(w);
    jw_key(w, S("g"));
    jw_f32(w, 0.4f);
    jw_key(w, S("h"));
    jw_obj(w);
    jw_key(w, S("i"));
    Arena *a = arena_new();
    Json v = json_const(a, "[{\"j\":1}]");
    jw_json(w, &v); // copied or printed at once: `v` may go right after
    arena_free(a);
    jw_key(w, S("k"));
    jw_f64(w, 1e300);
    jw_obj_end(w);
    jw_obj_end(w);
}

TEST(writer) {
    Arena *a = arena_new();
    Buf b = {};
    JsonWriter w = jw_text(&b);
    write_sample(&w);
    Str compact =
        S("{\"a\":[-1,2,false,null,null,\"\"],\"e\":{},\"f\":[],\"g\":0.4,\"h\":{\"i\":[{\"j\":1}],\"k\":1e+300}}");
    CHECK_STR(buf_view(&b), compact);
    b.len = 0;
    w = jw_text(&b);
    w.pretty = true;
    write_sample(&w);
    Str pretty = S(
        "{\n  \"a\": [\n    -1,\n    2,\n    false,\n    null,\n    null,\n    \"\"\n  ],\n  \"e\": {},\n  \"f\": [],\n  \"g\": 0.4,\n  \"h\": {\n    \"i\": [\n      {\n        \"j\": 1\n      }\n    ],\n    \"k\": 1e+300\n  }\n}");
    CHECK_STR(buf_view(&b), pretty);
    w = jw_tree(a);
    write_sample(&w);
    Str widened = str_replace(a, compact, S("0.4,"), S("0.4000000059604645,"));
    CHECK_STR(json_text(a, &w.root), widened);
    Json reparsed = json_const(a, str_c(a, compact));
    b.len = 0;
    w = jw_text(&b);
    w.pretty = true;
    jw_json(&w, &reparsed);
    CHECK_STR(buf_view(&b), pretty);
    CHECK_STR(json_text_pretty(a, &reparsed), pretty);
    // A key written twice keeps its first place in a tree, as a serde_json map does.
    w = jw_tree(a);
    jw_obj(&w);
    jw_key(&w, S("x"));
    jw_i64(&w, 1);
    jw_key(&w, S("y"));
    jw_i64(&w, 2);
    jw_key(&w, S("x"));
    jw_i64(&w, 3);
    jw_obj_end(&w);
    CHECK_STR(json_text(a, &w.root), S("{\"x\":3,\"y\":2}"));
    buf_free(&b);
    arena_free(a);
}

TEST(nesting) {
    Arena *a = arena_new();
    Buf b = {};
    for (int i = 0; i < 1000000; i++) buf_char(&b, '[');
    Json v;
    Err err = {};
    CHECK(!json_parse(a, buf_view(&b), &v, &err));
    CHECK_STR(err.msg, S("recursion limit exceeded at line 1 column 128"));
    buf_free(&b);
    arena_free(a);
}

TEST(big_objects) {
    Arena *a = arena_new();
    Buf b = {};
    buf_char(&b, '{');
    for (int i = 0; i < 100000; i++) buf_fmt(&b, "\"k%d\":%d,", i % 60000, i);
    buf_str(&b, S("\"last\":0}"));
    Json v, w;
    Err err = {};
    REQUIRE(json_parse(a, buf_view(&b), &v, &err));
    CHECK_INT(json_len(&v), 60001);
    CHECK_STR(v.obj.fields[1].key, S("k1"));
    int64_t i = 0;
    CHECK(json_i64(json_get(&v, "k1"), &i) && i == 60001);
    CHECK(json_i64(json_get(&v, "k59999"), &i) && i == 59999);
    // Equal whatever the order, without taking quadratic time.
    w = json_copy(a, &v);
    for (size_t l = 0, r = w.obj.len - 1; l < r; l++, r--) {
        JsonField t = w.obj.fields[l];
        w.obj.fields[l] = w.obj.fields[r];
        w.obj.fields[r] = t;
    }
    CHECK(json_eq(&v, &w));
    w.obj.fields[7].value = json_null();
    CHECK(!json_eq(&v, &w));
    buf_free(&b);
    arena_free(a);
}

TEST(memory_of_strings) {
    Arena *a = arena_new();
    Buf b = {};
    buf_char(&b, '[');
    for (int i = 0; i < 20000; i++)
        buf_str(&b, S("\"a longer string with an escape\\n in it, and some more text to come\","));
    buf_str(&b, S("\"\"]"));
    Json v;
    Err err = {};
    size_t before = arena_used(a);
    REQUIRE(json_parse(a, buf_view(&b), &v, &err));
    CHECK(arena_used(a) - before < 3 * b.len);
    CHECK_STR(v.arr.items[19999].s, S("a longer string with an escape\n in it, and some more text to come"));
    buf_free(&b);
    arena_free(a);
}

// Damaged documents must be refused or read, never crash; what is read must print as something readable.
static void try_document(Arena *a, const char *bytes, size_t len) {
    char *exact = xmalloc(len ? len : 1); // no spare byte after it, so the sanitizer sees an overrun
    if (len) memcpy(exact, bytes, len);
    Json v, back;
    Err err = {};
    if (json_parse(a, (Str){exact, len}, &v, &err)) {
        Str text = json_text(a, &v);
        test_checks++;
        if (!json_parse(a, text, &back, &err)) CHECK_FAILED("own output refused: %.*s", STR_ARG(err.msg));
    } else {
        test_checks++;
        if (!str_has(err.msg, S(" at line "))) CHECK_FAILED("no position: %.*s", STR_ARG(err.msg));
    }
    JsonParser p;
    jp_init(&p, a, (Str){exact, len});
    (void)jp_ignore(&p);
    jp_free(&p);
    free(exact);
}

TEST(damaged_documents) {
    Arena *a = arena_new(), *keep = arena_new();
    const char *files[] = {"types/parse_errors.jsonl", "types/decode_types.jsonl", "types/strings_decode.jsonl"};
    const char *seeds[] = {"{\"a\":[1.5e3,-0,true,false,null,\"\\ud83d\\udda8 \\n ü\"],\"b\":{\"c\":{}}}",
                           "[18446744073709551616,1e-400,123456789012345678901234567890.5E+7,\"\\u0041\\\\\"]"};
    Str inputs[512];
    size_t n = 0;
    for (size_t i = 0; i < COUNT_OF(seeds); i++) inputs[n++] = str_from(seeds[i]);
    for (size_t f = 0; f < COUNT_OF(files); f++) {
        Json v;
        for (Str rest = golden_read(keep, files[f]); golden_line(keep, &rest, &v) && n < COUNT_OF(inputs);) {
            Str input = json_str(json_get(&v, "input"));
            if (!str_is_some(input)) input = unhex(keep, json_str(json_get(&v, "input_hex")));
            if (input.len && input.len < 400) inputs[n++] = input;
        }
    }
    static const char bytes[] = "{}[],:\"\\ue+-.0123456789tfn \n\x00\x01\x80\xc3\xf0\xed\xff";
    for (size_t i = 0; i < n; i++) {
        Str in = inputs[i];
        for (size_t cut = 0; cut <= in.len; cut++) try_document(a, in.ptr, cut);
        for (int round = 0; round < 100; round++) {
            char *m = str_c(a, in);
            size_t len = in.len;
            for (int k = 0; k <= round % 4; k++) m[next_random() % len] = bytes[next_random() % (sizeof(bytes) - 1)];
            if (round % 7 == 0) len = next_random() % (len + 1);
            try_document(a, m, len);
        }
        arena_reset(a);
    }
    arena_free(a);
    arena_free(keep);
}

TEST_MAIN
