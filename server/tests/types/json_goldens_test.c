// The goldens of tests/golden/types that pin down the JSON text itself: numbers, strings, errors (base/json.h).
#include "base/hash.h"
#include "test.h"
#include "types/types.h"

static Str hex_bytes(Arena *a, const Json *v) {
    Str hex = json_str(v), out = STR_NONE;
    if (!hex_decode(a, hex, &out)) die("hex: %.*s", STR_ARG(hex));
    return out;
}

static uint64_t hex_number(Str hex) {
    uint64_t bits = 0;
    for (size_t i = 0; i < hex.len; i++)
        bits = bits * 16 + (uint64_t)(hex.ptr[i] <= '9' ? hex.ptr[i] - '0' : hex.ptr[i] - 'a' + 10);
    return bits;
}

static void float_texts(const char *file, bool single, int want_lines) {
    Arena *a = arena_new();
    int lines = 0;
    Json line;
    for (Str rest = golden_read(a, file); golden_line(a, &rest, &line); lines++) {
        Str hex = json_str(json_at(&line, 0));
        test_context = str_c(a, hex);
        uint64_t bits = hex_number(hex);
        double d;
        float f;
        uint32_t low = (uint32_t)bits;
        memcpy(&d, &bits, sizeof d);
        memcpy(&f, &low, sizeof f);
        for (int widened = 0; widened < 2; widened++) {
            Buf b = {};
            JsonWriter w = widened ? jw_text_widened(&b) : jw_text(&b);
            if (single)
                jw_f32(&w, f);
            else
                jw_f64(&w, d);
            CHECK_STR(buf_view(&b), json_str(json_at(&line, 1 + (size_t)widened)));
            buf_free(&b);
        }
    }
    CHECK_INT(lines, want_lines);
    arena_free(a);
}

TEST(f64_jsonl) { float_texts("types/f64.jsonl", false, 638); }
TEST(f32_jsonl) { float_texts("types/f32.jsonl", true, 862); }

TEST(integers_jsonl) {
    Arena *a = arena_new();
    int lines = 0;
    Json line;
    for (Str rest = golden_read(a, "types/integers.jsonl"); golden_line(a, &rest, &line); lines++) {
        Json v;
        Err err = {};
        REQUIRE(json_parse(a, json_str(json_at(&line, 0)), &v, &err));
        CHECK_STR(json_text(a, &v), json_str(json_at(&line, 1)));
    }
    CHECK_INT(lines, 8);
    arena_free(a);
}

TEST(number_parse_jsonl) {
    Arena *a = arena_new();
    int lines = 0;
    Json line;
    for (Str rest = golden_read(a, "types/number_parse.jsonl"); golden_line(a, &rest, &line); lines++) {
        Str input = json_str(json_get(&line, "input")), error = json_str(json_get(&line, "error"));
        test_context = str_c(a, input);
        Json v;
        Err err = {};
        bool ok = json_parse(a, input, &v, &err);
        CHECK_INT(ok, !str_is_some(error));
        if (!ok) {
            CHECK_STR(err.msg, error);
            continue;
        }
        CHECK_STR(json_text(a, &v), json_str(json_get(&line, "value")));
        double d = 0;
        float f = 0;
        CHECK(type_parse(a, &T_F64, input, &d, &err));
        CHECK(type_parse(a, &T_F32, input, &f, &err));
        uint64_t d_bits;
        uint32_t f_bits;
        memcpy(&d_bits, &d, sizeof d);
        memcpy(&f_bits, &f, sizeof f);
        CHECK(d_bits == hex_number(json_str(json_get(&line, "f64_bits"))));
        CHECK(f_bits == hex_number(json_str(json_get(&line, "f32_bits"))));
    }
    CHECK_INT(lines, 435);
    arena_free(a);
}

TEST(strings_encode_jsonl) {
    Arena *a = arena_new();
    int lines = 0;
    Json line;
    for (Str rest = golden_read(a, "types/strings_encode.jsonl"); golden_line(a, &rest, &line); lines++) {
        Json s = json_from_str(hex_bytes(a, json_get(&line, "utf8_hex")));
        CHECK_STR(json_text(a, &s), json_str(json_get(&line, "encoded")));
    }
    CHECK_INT(lines, 61);
    arena_free(a);
}

TEST(strings_decode_jsonl) {
    Arena *a = arena_new();
    int lines = 0;
    Json line;
    for (Str rest = golden_read(a, "types/strings_decode.jsonl"); golden_line(a, &rest, &line); lines++) {
        Str input = hex_bytes(a, json_get(&line, "input_hex"));
        test_context = str_c(a, json_str(json_get(&line, "input_hex")));
        Str text = STR_NONE;
        Err err = {};
        bool ok = type_parse(a, &T_STR, input, &text, &err);
        if (json_get(&line, "string_error")) {
            CHECK(!ok);
            if (!ok) CHECK_STR(err.msg, json_str(json_get(&line, "string_error")));
        } else {
            CHECK(ok);
            if (ok) CHECK_STR(text, hex_bytes(a, json_get(&line, "string_hex")));
        }
        Json v;
        err = (Err){};
        ok = json_parse(a, input, &v, &err);
        if (json_get(&line, "value_error")) {
            CHECK(!ok);
            if (!ok) CHECK_STR(err.msg, json_str(json_get(&line, "value_error")));
        } else {
            CHECK(ok);
            if (ok) CHECK_STR(json_text(a, &v), json_str(json_get(&line, "value")));
        }
    }
    CHECK_INT(lines, 34);
    arena_free(a);
}

TEST(parse_errors_jsonl) {
    Arena *a = arena_new();
    int lines = 0;
    Json line;
    Str rest = golden_read(a, "types/parse_errors.jsonl"), text;
    // The lines hold documents nested past the parser's limit, so they are read as they are, not with golden_line.
    while (str_next_line(&rest, &text)) {
        if (text.len == 0) continue;
        Err err = {};
        REQUIRE(json_parse(a, text, &line, &err));
        lines++;
        Str input = json_str(json_get(&line, "input"));
        test_context = str_c(a, str_sub(input, 0, 80));
        Json v;
        bool ok = json_parse(a, input, &v, &err);
        CHECK_INT(ok, json_bool(json_get(&line, "ok"), false));
        if (ok)
            CHECK_STR(json_text(a, &v), json_str(json_get(&line, "output")));
        else
            CHECK_STR(err.msg, json_str(json_get(&line, "error")));
    }
    CHECK_INT(lines, 65);
    arena_free(a);
}

TEST_MAIN
