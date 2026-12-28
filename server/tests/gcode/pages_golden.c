// Every preview case of tests/golden/gcode, byte for byte.
#include "base/hash.h"
#include "gcode/gcode.h"
#include "test.h"
#include <math.h>

static Str case_input(Arena *a, const Json *input) {
    Buf b = {};
    Str s = json_str(json_get(input, "text"));
    if (str_is_some(s)) buf_str(&b, s);
    s = json_str(json_get(input, "hex"));
    if (str_is_some(s)) {
        Str raw;
        if (!hex_decode(a, s, &raw)) die("bad hex");
        buf_str(&b, raw);
    }
    s = json_str(json_get(input, "file"));
    if (str_is_some(s)) buf_str(&b, golden_read(a, str_c(a, str_fmt(a, "gcode/%.*s", STR_ARG(s)))));
    const Json *parts = json_get(input, "parts");
    for (size_t i = 0; i < json_len(parts); i++) {
        const Json *part = json_at(parts, i);
        uint64_t repeat = 0;
        json_u64(json_get(part, "repeat"), &repeat);
        Str piece = json_str(json_get(part, "text"));
        if (!str_is_some(piece) && !hex_decode(a, json_str(json_get(part, "hex")), &piece)) die("bad hex");
        while (repeat--) buf_str(&b, piece);
    }
    return buf_take(&b, a);
}

// The pages as the golden wrote them: the compact JSON of each element of the array that starts at `from` in `text`.
static void check_texts(const Str text, size_t from, const Json *array, const PageList *got) {
    CHECK_INT(got->len, json_len(array));
    size_t start = from + 1; // past the `[`
    for (size_t i = 0; i < json_len(array) && i < got->len; i++) {
        size_t end = json_at(array, i)->end;
        CHECK_STR(got->items[i], str_sub(text, start, end));
        start = end + 1; // past the `,`
    }
}

static void check_preview(Arena *a, Str line, const Json *preview, const PageList *got) {
    const Json *pages = json_get(preview, "pages");
    if (pages) {
        ptrdiff_t at = str_find(line, S("\"preview\":{\"pages\":["));
        REQUIRE(at >= 0);
        check_texts(line, (size_t)at + strlen("\"preview\":{\"pages\":"), pages, got);
    }
    Str file = json_str(json_get(preview, "file"));
    if (str_is_some(file)) {
        Str text = golden_read(a, str_c(a, str_fmt(a, "gcode/%.*s", STR_ARG(file))));
        Json array;
        Err err = {};
        REQUIRE(json_parse(a, text, &array, &err));
        check_texts(text, 0, &array, got);
    }
    const Json *digest = json_get(preview, "digest");
    if (digest) {
        CHECK_INT(got->len, json_len(digest));
        for (size_t i = 0; i < json_len(digest) && i < got->len; i++) {
            const Json *d = json_at(digest, i);
            uint64_t bytes = 0;
            CHECK(json_u64(json_get(d, "bytes"), &bytes));
            CHECK_INT(got->items[i].len, bytes);
            Str hash = str_fmt(a, "%016llx", (unsigned long long)fnv1a64(got->items[i].ptr, got->items[i].len));
            CHECK_STR(hash, json_str(json_get(d, "fnv1a64")));
        }
    }
    CHECK(pages || digest || str_is_some(file));
}

TEST(every_golden_preview) {
    Arena *file = arena_new();
    Str rest = golden_read(file, "gcode/cases.jsonl");
    int gcode = 0, stl = 0;
    for (Str line; str_next_line(&rest, &line);) {
        if (!line.len) continue;
        Arena *a = arena_new();
        Json c;
        Err err = {};
        REQUIRE(json_parse(a, line, &c, &err));
        Str kind = json_str(json_get(&c, "kind"));
        const Json *preview = json_get(&c, "preview");
        bool is_stl = str_eq(kind, S("stl"));
        if (is_stl || (str_eq(kind, S("gcode")) && preview)) {
            test_context = str_c(file, json_str(json_get(&c, "id")));
            Str input = case_input(a, json_get(&c, "input"));
            Str past = json_str(json_get(&c, "past_end_error"));
            PageList pages;
            Str one;
            if (is_stl) {
                stl++;
                Str want = json_str(json_get(&c, "error"));
                bool ok = stl_pages(a, input, &pages, &err);
                CHECK(ok == !str_is_some(want));
                if (ok && !str_is_some(want)) {
                    check_preview(a, line, preview, &pages);
                    REQUIRE(stl_page(a, input, pages.len - 1, &one, &err));
                    CHECK_STR(one, pages.items[pages.len - 1]);
                    CHECK(!stl_page(a, input, pages.len, &one, &err));
                    CHECK_STR(err.msg, past);
                } else if (!ok) {
                    CHECK_STR(err.msg, want);
                    Err again = {};
                    CHECK(!stl_page(a, input, 0, &one, &again));
                    CHECK_STR(again.msg, want);
                }
            } else {
                gcode++;
                Str text = utf8_lossy(a, input);
                gcode_pages(a, text, &pages);
                check_preview(a, line, preview, &pages);
                REQUIRE(gcode_page(a, text, 0, &one, &err));
                CHECK_STR(one, pages.items[0]);
                CHECK(!gcode_page(a, text, pages.len, &one, &err));
                CHECK_STR(err.msg, past);
                CHECK(!gcode_page(a, text, SIZE_MAX, &one, &err));
            }
        }
        arena_free(a);
    }
    printf("     %d G-code and %d STL cases\n", gcode, stl);
    CHECK(gcode > 100);
    CHECK(stl > 20);
    arena_free(file);
}

// The fast number writer says what the JSON writer says.
TEST(numbers_are_written_as_json_writes_them) {
    uint64_t seed = 12345;
    Buf fast = {}, slow = {};
    for (int i = 0; i < 300000; i++) {
        seed = seed * 6364136223846793005ull + 1442695040888963407ull;
        double v = (double)(int64_t)seed;
        const double scales[] = {1e18, 1e16, 1e14, 1e12, 1e9, 1e6, 1e3, 1.0};
        v /= scales[(seed >> 3) & 7];
        if (i % 3 == 0) v = round(v * 100.0) / 100.0 + 0.0;
        if (i % 3 == 1) v = round(v * 1000.0) / 1000.0 + 0.0;
        fast.len = slow.len = 0;
        preview_number(&fast, v);
        JsonWriter w = jw_text(&slow);
        jw_f64(&w, v);
        CHECK_STR(buf_view(&fast), buf_view(&slow));
    }
    const double odd[] = {0.0, -0.0, 0.001, -0.001, 1e12, -1e12, 999999999999.999, 1e16, 1e300, INFINITY, NAN, 5e-324};
    for (size_t i = 0; i < COUNT_OF(odd); i++) {
        fast.len = slow.len = 0;
        preview_number(&fast, odd[i]);
        JsonWriter w = jw_text(&slow);
        jw_f64(&w, odd[i]);
        CHECK_STR(buf_view(&fast), buf_view(&slow));
    }
    buf_free(&fast);
    buf_free(&slow);
}

TEST_MAIN
