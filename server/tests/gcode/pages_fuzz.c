// Mutated and truncated input: no crash, no sanitizer report, and every page is JSON.
#include "gcode/gcode.h"
#include "test.h"

static uint64_t seed = 99;
static size_t below(size_t n) {
    seed = seed * 6364136223846793005ull + 1442695040888963407ull;
    return n ? (seed >> 16) % n : 0;
}

// Bytes that mean something to the two readers.
static const char *const PIECES[] = {
    "vertex ",
    "solid",
    "\n",
    "\r\n",
    " ",
    "\v",
    "nan",
    "inf",
    "1e999",
    "-",
    "1e308",
    "G1 ",
    "G91\n",
    "G92 ",
    "X",
    "Y",
    "Z",
    "E",
    ";",
    ";LAYER_CHANGE\n",
    ";Z:",
    ";TYPE:wall\n",
    "; EXECUTABLE_BLOCK_END\n",
    "M83\n",
    "\xEF\xBB\xBF",
    "\xff",
    "\xc3",
    "\"\\",
    "\0\0\0\0",
    "\xff\xff\xff\xff",
    "\x00\x00\xc0\x7f",
    "4294967295",
    "+",
};

// A copy of exactly the size of the result, so the sanitizer sees any read past the end.
static Str mutate(Str in, size_t *len) {
    Buf b = {};
    buf_str(&b, in);
    for (size_t edits = 1 + below(6); edits--;) {
        size_t at = below(b.len + 1);
        switch (below(5)) {
        case 0: b.len = at; break;
        case 1:
            if (at < b.len) b.ptr[at] = (char)below(256);
            break;
        case 2:
            if (at < b.len) {
                size_t n = 1 + below(MIN(b.len - at, 200));
                memmove(b.ptr + at, b.ptr + at + n, b.len - at - n);
                b.len -= n;
            }
            break;
        default: {
            const char *piece = PIECES[below(COUNT_OF(PIECES))];
            size_t n = *piece ? strlen(piece) : 4;
            if (at + n > b.len) {
                buf_add(&b, piece, n);
            } else {
                memcpy(b.ptr + at, piece, n);
            }
        }
        }
    }
    char *exact = xmalloc(b.len ? b.len : 1);
    if (b.len) memcpy(exact, b.ptr, b.len);
    *len = b.len;
    buf_free(&b);
    return (Str){exact, *len};
}

static void check_json(Arena *a, const PageList *pages) {
    for (size_t i = 0; i < pages->len; i++) {
        Json v;
        Err err = {};
        CHECK(json_parse(a, pages->items[i], &v, &err));
    }
}

static void stl_rounds(Str in, int rounds) {
    for (int i = 0; i < rounds; i++) {
        size_t len;
        Str m = mutate(in, &len);
        Arena *a = arena_new();
        PageList pages;
        Err err = {};
        if (stl_pages(a, m, &pages, &err))
            check_json(a, &pages);
        else
            CHECK(err.msg.len > 0);
        arena_free(a);
        free((char *)m.ptr);
    }
}

TEST(mutated_stl) {
    Arena *a = arena_new();
    stl_rounds(golden_read(a, "gcode/inputs/stl_ascii_cube.stl"), 3000);
    Buf b = {};
    static const char header[80] = "binary";
    buf_add(&b, header, 80);
    buf_add(&b, "\x03\0\0\0", 4);
    for (int t = 0; t < 3; t++) {
        for (int k = 0; k < 12; k++) {
            float f = (float)(t * 12 + k) / 7.0f;
            buf_add(&b, &f, 4);
        }
        buf_add(&b, "\0\0", 2);
    }
    stl_rounds(buf_view(&b), 3000);
    // Every prefix of both.
    for (size_t n = 0; n <= b.len; n++) {
        PageList pages;
        Err err = {};
        Str exact = {memcpy(xmalloc(n ? n : 1), b.ptr, n), n};
        stl_pages(a, exact, &pages, &err);
        free((char *)exact.ptr);
    }
    buf_free(&b);
    arena_free(a);
}

TEST(mutated_gcode) {
    Arena *a = arena_new();
    Str files[] = {golden_read(a, "gcode/inputs/test_cube.gcode"), golden_read(a, "gcode/inputs/test_vase.gcode")};
    for (int i = 0; i < 1500; i++) {
        size_t len;
        Str whole = files[i % 2];
        size_t from = below(whole.len);
        Str m = mutate(str_sub(whole, from, from + 100 + below(3000)), &len);
        Arena *one = arena_new();
        PageList pages;
        gcode_pages(one, m, &pages);
        CHECK(pages.len >= 1);
        check_json(one, &pages);
        arena_free(one);
        free((char *)m.ptr);
    }
    arena_free(a);
}

TEST_MAIN
