// The letters: against numbers and pixels taken from Pillow 13.0.0's load_default(14) and (18), against a font made
// here (parts, curves, damage), and against mangled copies of the real one.
#include "cad/font.h"
#include "test.h"
#include <math.h>

static Image white(Arena *a, int w, int h) {
    Image img = {(uint32_t)w, (uint32_t)h, 3, arena_alloc(a, (size_t)w * (size_t)h * 3)};
    memset(img.pixels, 255, (size_t)w * (size_t)h * 3);
    return img;
}
static int grey(const Image *img, int x, int y) { return img->pixels[3 * ((size_t)y * img->width + (size_t)x)]; }
static TextStyle black(int size, const char *anchor) { return (TextStyle){size, {0, 0, 0}, anchor, 0, {}}; }

// The box of everything that is not white: {left, top, right, bottom}, the last two outside.
typedef struct Box2 {
    int left, top, right, bottom;
} Box2;
static Box2 inked(const Image *img) {
    Box2 b = {INT32_MAX, INT32_MAX, INT32_MIN, INT32_MIN};
    for (int y = 0; y < (int)img->height; y++)
        for (int x = 0; x < (int)img->width; x++)
            for (int c = 0; c < 3; c++)
                if (img->pixels[3 * ((size_t)y * img->width + (size_t)x) + (size_t)c] != 255)
                    b = (Box2){MIN(b.left, x), MIN(b.top, y), MAX(b.right, x + 1), MAX(b.bottom, y + 1)};
    return b;
}

TEST(widths_are_those_of_pillow) {
    Arena *a = arena_new();
    const Font *f = font_default(a);
    CHECK_INT(font_width(f, S("cut at x=10, seen from right"), 14), 171);
    CHECK_INT(font_width(f, S("cut at x=10, seen from right"), 18), 223);
    CHECK_INT(font_width(f, S("mm; X across, Y up"), 14), 117);
    CHECK_INT(font_width(f, S("mm; X across, Y up"), 18), 152);
    CHECK_INT(font_width(f, S("20 mm"), 14), 41);
    CHECK_INT(font_width(f, S("20 mm"), 18), 54);
    CHECK_INT(font_width(f, S("o"), 14), 9); // the hinter's, not 586 units rounded
    CHECK_INT(font_width(f, S("z"), 14), 8);
    CHECK_INT(font_width(f, S("h"), 18), 10);
    CHECK_INT(font_width(f, S(""), 14), 0);
    CHECK_INT(font_width(f, S("o"), 100), 59); // no hints at this size: 586 units
    arena_free(a);
}

TEST(the_pixels_of_an_H_are_those_of_pillow) {
    Arena *a = arena_new();
    Image img = white(a, 16, 20);
    font_draw(font_default(a), &img, 2, 2, S("H"), black(14, "la"));
    static const int stem[16] = {255, 255, 255, 191, 0, 239, 255, 255, 255, 191, 0, 239, 255, 255, 255, 255};
    static const int bar[16] = {255, 255, 255, 191, 0, 7, 7, 7, 7, 5, 0, 239, 255, 255, 255, 255};
    for (int y = 0; y < 20; y++)
        for (int x = 0; x < 16; x++) CHECK_INT(grey(&img, x, y), y < 6 || y > 15 ? 255 : y == 11 ? bar[x] : stem[x]);
    arena_free(a);
}

TEST(anchors_and_fractions_of_a_pixel) {
    Arena *a = arena_new();
    const Font *f = font_default(a);
    Image img = white(a, 60, 60);
    font_draw(f, &img, 10, 10, S("H"), black(14, "la"));
    Box2 la = inked(&img);
    CHECK_INT(la.top, 14); // ascender 14, capitals 10
    CHECK_INT(la.bottom, 24);
    struct {
        const char *anchor;
        double x, y;
        int dx, dy; // from where "la" put it
    } cases[] = {
        {"ra", 20, 10, 0, 0},    {"ma", 15, 10, 0, 0},     {"rs", 20, 24, 0, 0},    {"mm", 15, 19, 0, 0},
        {"la", 10.25, 10, 0, 0}, {"la", 10.5, 10, 1, 0},   {"la", 10.75, 10, 1, 0}, {"la", 10, 10.5, 0, 0},
        {"la", 10, 10.75, 0, 1}, {"la", 11.9, 12.0, 2, 2},
    };
    for (size_t i = 0; i < COUNT_OF(cases); i++) {
        Image other = white(a, 60, 60);
        font_draw(f, &other, cases[i].x, cases[i].y, S("H"), black(14, cases[i].anchor));
        Box2 b = inked(&other);
        test_context = cases[i].anchor;
        CHECK_INT(b.left - la.left, cases[i].dx);
        CHECK_INT(b.top - la.top, cases[i].dy);
    }
    test_context = "";
    arena_free(a);
}

TEST(an_outline_goes_round_the_letters) {
    Arena *a = arena_new();
    const Font *f = font_default(a);
    Image img = white(a, 40, 40);
    for (int i = 0; i < 40 * 40; i++) img.pixels[3 * i + 1] = 0; // purple ground
    TextStyle style = {14, {0, 0, 0}, "mm", 3, {255, 255, 255}};
    font_draw(f, &img, 20, 20, S("I"), style);
    int solid = 0, ink = 0, left = 40, right = 0;
    for (int y = 0; y < 40; y++)
        for (int x = 0; x < 40; x++) {
            const uint8_t *p = img.pixels + 3 * (y * 40 + x);
            if (p[1] == 255) solid++, left = MIN(left, x), right = MAX(right, x);
            if (p[0] < 100) ink++;
        }
    CHECK(ink >= 8 && ink <= 20);     // one stem, 10 high
    CHECK(solid > 45 && solid < 110); // the white border: the stem grown by 3, less the stem
    CHECK(right - left >= 6 && right - left <= 9);
    arena_free(a);
}

TEST(text_off_the_picture_is_cut_not_written) {
    Arena *a = arena_new();
    const Font *f = font_default(a);
    Image img = white(a, 12, 9);
    font_draw(f, &img, -5, -9, S("WWWWWWWW"), black(18, "la"));
    CHECK(inked(&img).left == 0);
    font_draw(f, &img, 1e9, 3, S("W"), black(18, "la"));
    font_draw(f, &img, NAN, 3, S("W"), black(18, "la"));
    font_draw(f, &img, 3, 3, S("W"), black(0, "la"));
    font_draw(f, &img, -900, 3, S("W"), black(18, "la"));
    arena_free(a);
}

// ---- a font made here -----------------------------------------------------------------------------------------------
static void be16(Buf *b, int v) { buf_char(b, (char)(v >> 8)), buf_char(b, (char)v); }
static void be32(Buf *b, uint32_t v) { be16(b, (int)(v >> 16)), be16(b, (int)(v & 0xFFFF)); }

static void simple(Buf *g, int count, const int (*points)[2], const uint8_t *on) {
    be16(g, 1);
    for (int i = 0; i < 4; i++) be16(g, 0); // the box, which we do not read
    be16(g, count - 1);
    be16(g, 0);
    for (int i = 0; i < count; i++) buf_char(g, (char)on[i]);
    for (int axis = 0; axis < 2; axis++)
        for (int i = 0; i < count; i++) be16(g, points[i][axis] - (i ? points[i - 1][axis] : 0));
}
static void part(Buf *g, int flags, int glyph, int x, int y) {
    be16(g, flags | 3); // words, an offset
    be16(g, glyph);
    be16(g, x);
    be16(g, y);
}
static void composite(Buf *g) {
    be16(g, -1);
    for (int i = 0; i < 4; i++) be16(g, 0);
}

// Glyphs: 'a' a square of half an em; 'b' two of them, corner to corner; 'c' is made of itself twice; 'd' a square half
// as large (a scaled part); 'e' a circle of control points alone.
static Str made_font(Arena *a) {
    Buf glyf = {}, loca = {};
    be16(&loca, 0);
    be16(&loca, 0); // glyph 0 is empty
    static const int square[4][2] = {{0, 0}, {0, 500}, {500, 500}, {500, 0}};
    static const uint8_t all_on[4] = {1, 1, 1, 1}, all_off[4] = {0, 0, 0, 0};
    simple(&glyf, 4, square, all_on);
    be16(&loca, (int)glyf.len / 2);
    composite(&glyf);
    part(&glyf, 32, 1, 0, 0);
    part(&glyf, 0, 1, 500, 500);
    be16(&loca, (int)glyf.len / 2);
    composite(&glyf);
    part(&glyf, 32, 3, 0, 0);
    part(&glyf, 0, 3, 1, 1);
    be16(&loca, (int)glyf.len / 2);
    composite(&glyf);
    part(&glyf, 8, 1, 0, 0);
    be16(&glyf, 8192); // 0.5
    be16(&loca, (int)glyf.len / 2);
    static const int ring[4][2] = {{0, 0}, {0, 800}, {800, 800}, {800, 0}};
    simple(&glyf, 4, ring, all_off);
    be16(&loca, (int)glyf.len / 2);

    Buf head = {}, hhea = {}, maxp = {}, hmtx = {}, cmap = {};
    for (int i = 0; i < 27; i++) be16(&head, i == 9 ? 1000 : 0);
    for (int i = 0; i < 18; i++) be16(&hhea, i == 2 ? 1000 : i == 17 ? 6 : 0);
    be32(&maxp, 0x5000);
    be16(&maxp, 6);
    for (int i = 0; i < 6; i++) be16(&hmtx, 1000), be16(&hmtx, 0);
    be16(&cmap, 0);
    be16(&cmap, 1);
    be16(&cmap, 3);
    be16(&cmap, 1);
    be32(&cmap, 12);
    int format4[] = {4, 32, 0, 4, 0, 0, 0, 'e', 0xFFFF, 0, 'a', 0xFFFF, (1 - 'a') & 0xFFFF, 1, 0, 0};
    for (size_t i = 0; i < COUNT_OF(format4); i++) be16(&cmap, format4[i]);

    struct {
        const char *tag;
        Buf *data;
    } tables[] = {{"cmap", &cmap}, {"glyf", &glyf}, {"head", &head}, {"hhea", &hhea},
                  {"hmtx", &hmtx}, {"loca", &loca}, {"maxp", &maxp}};
    Buf ttf = {};
    be32(&ttf, 0x10000);
    be16(&ttf, COUNT_OF(tables));
    be16(&ttf, 0), be16(&ttf, 0), be16(&ttf, 0);
    size_t at = 12 + 16 * COUNT_OF(tables);
    for (size_t i = 0; i < COUNT_OF(tables); i++) {
        buf_add(&ttf, tables[i].tag, 4);
        be32(&ttf, 0);
        be32(&ttf, (uint32_t)at);
        be32(&ttf, (uint32_t)tables[i].data->len);
        at += tables[i].data->len;
    }
    for (size_t i = 0; i < COUNT_OF(tables); i++) {
        buf_add(&ttf, tables[i].data->ptr, tables[i].data->len);
        buf_free(tables[i].data);
    }
    return buf_take(&ttf, a);
}

static Image drawn(Arena *a, const Font *f, const char *text, int size) {
    Image img = white(a, 220, 220);
    font_draw(f, &img, 10, 110, str_from(text), black(size, "ls"));
    return img;
}

TEST(parts_scales_curves_and_exact_coverage) {
    Arena *a = arena_new();
    const Font *f = nullptr;
    Err err = {};
    REQUIRE(font_open(a, made_font(a), STR_NONE, &f, &err));
    CHECK_INT(font_width(f, S("abz"), 100), 300); // z is not there: glyph 0

    Image img = drawn(a, f, "a", 100);
    Box2 b = inked(&img);
    CHECK(b.left == 10 && b.top == 60 && b.right == 60 && b.bottom == 110);
    CHECK_INT(grey(&img, 10, 60), 0);
    CHECK_INT(grey(&img, 59, 109), 0);

    img = drawn(a, f, "a", 9); // 4.5 px: a half-covered column and row, 0.25 in the corner
    CHECK_INT(grey(&img, 14, 108), 127);
    CHECK_INT(grey(&img, 12, 105), 127);
    CHECK_INT(grey(&img, 14, 105), 191);

    img = drawn(a, f, "b", 100);
    CHECK_INT(grey(&img, 30, 90), 0);
    CHECK_INT(grey(&img, 90, 30), 0);
    CHECK_INT(grey(&img, 90, 90), 255);
    CHECK_INT(grey(&img, 30, 30), 255);

    img = drawn(a, f, "c", 100); // made of itself: given up, nothing drawn
    CHECK_INT(inked(&img).left, INT32_MAX);

    img = drawn(a, f, "d", 100);
    b = inked(&img);
    CHECK(b.left == 10 && b.top == 85 && b.right == 35 && b.bottom == 110);

    img = drawn(a, f, "e", 100); // only control points: the curve runs through the middles of the sides
    b = inked(&img);
    CHECK(b.left == 10 && b.top == 30 && b.right == 90 && b.bottom == 110);
    CHECK_INT(grey(&img, 50, 70), 0);
    CHECK_INT(grey(&img, 12, 32), 255); // the corner is rounded off
    double area = 0;
    for (int i = 0; i < 220 * 220; i++) area += (255 - img.pixels[3 * i]) / 255.0;
    // Four parabolas over half a diagonal square each: 80 * 80 * 5 / 6.
    CHECK(fabs(area - 80.0 * 80 * 5 / 6) < 20);
    arena_free(a);
}

// ---- damage ---------------------------------------------------------------------------------------------------------
static uint64_t seed = 0x2545F4914F6CDD1D;
static size_t any(size_t below) {
    seed ^= seed << 13, seed ^= seed >> 7, seed ^= seed << 17;
    return below ? seed % below : 0;
}

static void use(Arena *a, Str ttf, Str hints) {
    const Font *f = nullptr;
    Err err = {};
    // Exactly as long as it is, so that reading past the end shows.
    char *copy = xmalloc(ttf.len ? ttf.len : 1), *moves = xmalloc(hints.len ? hints.len : 1);
    if (ttf.len) memcpy(copy, ttf.ptr, ttf.len);
    if (hints.len) memcpy(moves, hints.ptr, hints.len);
    if (font_open(a, (Str){copy, ttf.len}, (Str){moves, hints.len}, &f, &err)) {
        Image img = white(a, 64, 32);
        TextStyle style = {14, {0, 0, 0}, "mm", 3, {255, 255, 255}};
        font_draw(f, &img, 32, 16, S("H12 abcde.é"), style);
        font_width(f, S("Wg@%&"), 18);
    }
    free(copy);
    free(moves);
}

TEST(mangled_fonts) {
    Arena *a = arena_new();
    Str made = made_font(a), real = {}, hints = {};
    REQUIRE(file_read(a, S("src/cad/aileron.ttf"), 1 << 20, &real, nullptr));
    REQUIRE(file_read(a, S("src/cad/aileron.hints"), 1 << 20, &hints, nullptr));
    Arena *scratch = arena_new();
    for (size_t cut = 0; cut <= made.len; cut++) use(scratch, str_sub(made, 0, cut), STR_NONE), arena_reset(scratch);
    for (size_t cut = 0; cut <= real.len; cut += 97) use(scratch, str_sub(real, 0, cut), hints), arena_reset(scratch);
    for (size_t cut = 0; cut <= hints.len; cut += 101) use(scratch, real, str_sub(hints, 0, cut)), arena_reset(scratch);
    for (int i = 0; i < 1500; i++) {
        bool which = i % 2;
        Str from = which ? made : real;
        char *bytes = xmalloc(from.len);
        memcpy(bytes, from.ptr, from.len);
        for (size_t k = 1 + any(8); k > 0; k--) bytes[any(from.len)] = (char)any(256);
        use(scratch, (Str){bytes, from.len}, which ? STR_NONE : hints);
        free(bytes);
        arena_reset(scratch);
    }
    arena_free(scratch);
    arena_free(a);
}

TEST_MAIN
