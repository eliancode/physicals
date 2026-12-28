// PNG decoding against a Python encoder, our encoders checked by Python's zlib, palettes, and JPEG sizes.
#include "base/hash.h"
#include "codec/codec.h"
#include "test.h"

static uint32_t rnd_state = 11;
static uint32_t rnd(void) {
    rnd_state ^= rnd_state << 13;
    rnd_state ^= rnd_state >> 17;
    rnd_state ^= rnd_state << 5;
    return rnd_state;
}

static const char *const DATA = "tests/codec/data/core";

static Str load(Arena *a, Str path) {
    Str out;
    Err err = {};
    if (!file_read(a, path, SIZE_MAX, &out, &err)) die("%.*s", STR_ARG(err.msg));
    return out;
}

static uint32_t le32_at(Str s, size_t at) {
    uint32_t v;
    memcpy(&v, s.ptr + at, 4);
    return v;
}

static size_t image_bytes(const Image *img) { return (size_t)img->width * img->height * (size_t)img->channels; }

static bool same_image(const Image *a, const Image *b) {
    return a->width == b->width && a->height == b->height && a->channels == b->channels &&
           !memcmp(a->pixels, b->pixels, image_bytes(a));
}

TEST(vectors) {
    Arena *a = arena_new();
    StrList names = {};
    Err err = {};
    REQUIRE(list_dir(a, str_from(DATA), &names, &err));
    int seen = 0;
    list_for(Str, name, &names) {
        if (!str_ends(*name, S(".png"))) continue;
        test_context = str_c(a, *name);
        Str png = load(a, path_join(a, str_from(DATA), *name));
        Str want = load(a, path_join(a, str_from(DATA), str_fmt(a, "%.*s.pix", STR_ARG(path_stem(*name)))));
        Image img;
        bool ok = png_decode(a, png, 10000, &img, &err);
        CHECK(ok);
        if (!ok) {
            fprintf(stderr, "  %.*s\n", STR_ARG(err.msg));
            continue;
        }
        CHECK_INT(img.width, le32_at(want, 0));
        CHECK_INT(img.height, le32_at(want, 4));
        CHECK_INT(img.channels, le32_at(want, 8));
        CHECK_INT(image_bytes(&img), want.len - 12);
        CHECK(image_bytes(&img) == want.len - 12 && !memcmp(img.pixels, want.ptr + 12, want.len - 12));
        seen++;
    }
    CHECK(seen > 50);
    arena_free(a);
}

TEST(limits) {
    Arena *a = arena_new();
    Str png = load(a, str_fmt(a, "%s/c2-d8-i0-t0.png", DATA));
    Image img;
    Err err = {};
    REQUIRE(png_decode(a, png, SIZE_MAX, &img, &err));
    size_t pixels = (size_t)img.width * img.height;
    CHECK(png_decode(a, png, pixels, &img, &err));
    CHECK(!png_decode(a, png, pixels - 1, &img, &err));
    CHECK_INT(err.kind, CODEC_TOO_BIG);
    // A header that claims two thousand million pixels square is refused before anything is set aside.
    char *huge = arena_copy(a, png.ptr, png.len);
    memcpy(huge + 16, "\x7f\xff\xff\xff\x7f\xff\xff\xff", 8);
    uint32_t crc = crc32(0, huge + 12, 17);
    for (int i = 0; i < 4; i++) huge[29 + i] = (char)(crc >> (24 - 8 * i));
    CHECK(!png_decode(a, (Str){huge, png.len}, SIZE_MAX, &img, &err));
    CHECK_INT(err.kind, CODEC_TOO_BIG);
    CHECK(!png_decode(a, S("not a picture"), 100, &img, &err));
    CHECK(!png_decode(a, S(""), 100, &img, &err));
    arena_free(a);
}

// Recomputes every chunk checksum, so that a change reaches what is behind it.
static void fix_crcs(char *png, size_t len) {
    for (size_t at = 8; at + 12 <= len;) {
        size_t n = 0;
        for (int i = 0; i < 4; i++) n = n << 8 | (unsigned char)png[at + i];
        if (n > len - at - 12) return;
        uint32_t crc = crc32(0, png + at + 4, n + 4);
        for (int i = 0; i < 4; i++) png[at + 8 + n + i] = (char)(crc >> (24 - 8 * i));
        at += n + 12;
    }
}

TEST(damaged) {
    Arena *a = arena_new(), *s = arena_new();
    static const char *const names[] = {"c3-d4-i1-t1", "c0-d16-i1-t1", "c6-d8-i0-t0", "c2-d8-i1-t1",
                                        "c3-d8-i0-t0", "c0-d1-i1-t0",  "tiny-2x3"};
    for (size_t n = 0; n < COUNT_OF(names); n++) {
        test_context = names[n];
        Str full = load(a, str_fmt(a, "%s/%s.png", DATA, names[n]));
        Image img;
        Err err = {};
        for (size_t cut = 0; cut < full.len; cut++) {
            Str part = {arena_copy(s, full.ptr, cut), cut};
            CHECK(!png_decode(s, part, 10000, &img, &err));
            arena_reset(s);
        }
        for (int i = 0; i < 3000; i++) {
            char *copy = arena_copy(s, full.ptr, full.len);
            for (int k = 0; k < 1 + i % 4; k++) {
                size_t at = 8 + rnd() % (full.len - 8);
                copy[at] = i % 2 ? (char)rnd() : (char)(copy[at] ^ (1 << (rnd() % 8)));
            }
            if (i % 5) fix_crcs(copy, full.len);
            if (png_decode(s, (Str){copy, full.len}, 10000, &img, &err)) {
                unsigned sum = 0; // every pixel it promises is there
                for (size_t k = 0; k < image_bytes(&img); k++) sum += img.pixels[k];
                CHECK(sum < UINT32_MAX);
            }
            arena_reset(s);
        }
    }
    arena_free(s);
    arena_free(a);
}

static void run_python(Arena *a, Str dir) {
    ProcSpec spec = {.in = FD_NULL, .out = FD_PIPE, .err = FD_PIPE};
    list_push(a, &spec.argv, S("python3"));
    list_push(a, &spec.argv, S("-I"));
    list_push(a, &spec.argv, S("tests/codec/make_vectors.py"));
    list_push(a, &spec.argv, S("check"));
    list_push(a, &spec.argv, dir);
    ProcResult result;
    Err err = {};
    REQUIRE(proc_run(a, spec, (ProcLimits){.timeout_ms = 120000}, &result, &err));
    CHECK_INT(result.exit_code, 0);
    if (result.exit_code != 0) fprintf(stderr, "%.*s\n", STR_ARG(result.err));
}

// What Python should read from a picture: its size, then its pixels.
static void save_pixels(Arena *a, Str dir, const char *name, const char *extension, const Image *img) {
    Buf b = {};
    uint32_t head[3] = {img->width, img->height, (uint32_t)img->channels};
    buf_add(&b, head, sizeof head);
    buf_add(&b, img->pixels, image_bytes(img));
    Err err = {};
    CHECK(file_write(a, path_join(a, dir, str_fmt(a, "%s.%s", name, extension)), buf_view(&b), 0600, &err));
    buf_free(&b);
}

static Image noise(Arena *a, uint32_t w, uint32_t h, int channels, int kind) {
    Image img = {w, h, channels, arena_alloc(a, (size_t)w * h * (size_t)channels)};
    for (uint32_t y = 0; y < h; y++)
        for (uint32_t x = 0; x < w; x++)
            for (int c = 0; c < channels; c++) {
                unsigned v = kind == 0   ? rnd()
                             : kind == 1 ? (x * 3 + y * 5 + (unsigned)c * 40)
                                         : ((x / 7 + y / 5) % 3) * 90;
                img.pixels[((size_t)y * w + x) * (size_t)channels + (size_t)c] = (uint8_t)v;
            }
    return img;
}

TEST(encode) {
    Arena *a = arena_new();
    Str dir = temp_dir(a, "png");
    static const uint32_t sizes[][2] = {{1, 1}, {7, 3}, {1, 40}, {64, 1}, {120, 90}};
    Err err = {};
    for (int channels = 1; channels <= 4; channels++) {
        if (channels == 2) continue;
        for (size_t s = 0; s < COUNT_OF(sizes); s++) {
            for (int kind = 0; kind < 3; kind++) {
                const char *name = str_c(a, str_fmt(a, "e%d-%zu-%d", channels, s, kind));
                test_context = name;
                Image img = noise(a, sizes[s][0], sizes[s][1], channels, kind), back;
                Str png = png_encode(a, &img);
                REQUIRE(png_decode(a, png, SIZE_MAX, &back, &err));
                if (channels == 1) { // decodes to three equal channels
                    CHECK_INT(back.channels, 3);
                    for (size_t i = 0; i < image_bytes(&img); i++) REQUIRE(back.pixels[3 * i] == img.pixels[i]);
                } else {
                    CHECK(same_image(&img, &back));
                }
                CHECK(file_write(a, path_join(a, dir, str_fmt(a, "%s.png", name)), png, 0600, &err));
                save_pixels(a, dir, name, "pix", &img);
            }
        }
    }
    run_python(a, dir);
    CHECK(remove_tree(a, dir, &err));
    arena_free(a);
}

static size_t colour_count(const Image *img, size_t stop) {
    uint32_t seen[1025];
    size_t n = 0;
    for (size_t i = 0; i < (size_t)img->width * img->height && n <= stop; i++) {
        uint32_t v = 0;
        memcpy(&v, img->pixels + i * (size_t)img->channels, (size_t)img->channels);
        size_t k = 0;
        while (k < n && seen[k] != v) k++;
        if (k == n) seen[n++] = v;
    }
    return n;
}

static double mean_error(const Image *a, const Image *b) {
    double sum = 0;
    for (size_t i = 0; i < image_bytes(a); i++) sum += abs(a->pixels[i] - b->pixels[i]);
    return sum / (double)image_bytes(a);
}

TEST(palette) {
    Arena *a = arena_new();
    Str dir = temp_dir(a, "png");
    Err err = {};
    // Few colours are kept exactly, whatever the bit depth.
    static const int counts[] = {1, 2, 3, 4, 5, 16, 17, 100, 256};
    for (size_t i = 0; i < COUNT_OF(counts); i++) {
        for (int channels = 3; channels <= 4; channels++) {
            const char *name = str_c(a, str_fmt(a, "p%d-%d", counts[i], channels));
            test_context = name;
            Image img = noise(a, 37, 29, channels, 0), back;
            for (size_t p = 0; p < 37 * 29; p++) {
                int v = (int)(p % (size_t)counts[i]);
                uint8_t colour[4] = {(uint8_t)v, (uint8_t)(255 - v), (uint8_t)(v * 7), (uint8_t)(v % 2 ? 128 : 255)};
                memcpy(img.pixels + p * (size_t)channels, colour, (size_t)channels);
            }
            Str png = png_encode_palette(a, &img, 256);
            REQUIRE(png_decode(a, png, SIZE_MAX, &back, &err));
            if (channels == 4 && counts[i] == 1) { // one opaque colour needs no alpha
                CHECK_INT(back.channels, 3);
                continue;
            }
            CHECK(same_image(&img, &back));
            CHECK(file_write(a, path_join(a, dir, str_fmt(a, "%s.png", name)), png, 0600, &err));
            save_pixels(a, dir, name, "pix", &img);
        }
    }
    // Many colours are reduced; a large white area stays exactly white.
    for (int kind = 0; kind < 2; kind++) {
        test_context = kind ? "gradient" : "noise";
        Image img = noise(a, 300, 200, 3, kind), back;
        memset(img.pixels, 255, image_bytes(&img) / 2);
        Str png = png_encode_palette(a, &img, 128);
        REQUIRE(png_decode(a, png, SIZE_MAX, &back, &err));
        CHECK(colour_count(&back, 128) <= 128);
        CHECK_INT(back.pixels[0], 255);
        CHECK_INT(back.pixels[1], 255);
        CHECK_INT(back.pixels[2], 255);
        CHECK(mean_error(&img, &back) < (kind ? 6 : 20));
        CHECK(file_write(a, path_join(a, dir, str_fmt(a, "n%d.png", kind)), png, 0600, &err));
        save_pixels(a, dir, kind ? "n1" : "n0", "pix", &back);
    }
    Image img = noise(a, 20, 20, 1, 0), back;
    REQUIRE(png_decode(a, png_encode_palette(a, &img, 2), SIZE_MAX, &back, &err));
    CHECK(colour_count(&back, 2) <= 2);
    run_python(a, dir);
    CHECK(remove_tree(a, dir, &err));
    arena_free(a);
}

// Every golden picture: we and Python read the same pixels, and our two encoders keep them.
TEST(goldens) {
    Arena *a = arena_new();
    Str dir = temp_dir(a, "png");
    Err err = {};
    static const char *const folders[] = {"tests/golden/workers", "tests/golden/cad"};
    StrList paths = {};
    for (int f = 0; f < 2; f++) list_push(a, &paths, str_from(folders[f]));
    int seen = 0;
    for (size_t i = 0; i < paths.len; i++) {
        Str path = paths.items[i];
        if (dir_exists(path)) {
            StrList names = {};
            REQUIRE(list_dir(a, path, &names, &err));
            list_for(Str, name, &names) list_push(a, &paths, path_join(a, path, *name));
            continue;
        }
        if (!str_ends(path, S(".png"))) continue;
        test_context = str_c(a, path);
        Str data = load(a, path);
        Image img, back;
        bool ok = png_decode(a, data, 1 << 26, &img, &err);
        CHECK(ok);
        if (!ok) {
            fprintf(stderr, "  %.*s\n", STR_ARG(err.msg));
            continue;
        }
        const char *name = str_c(a, str_fmt(a, "g%d", seen++));
        CHECK(file_write(a, path_join(a, dir, str_fmt(a, "%s.golden", name)), path_real(a, path), 0600, &err));
        save_pixels(a, dir, name, "decoded", &img);

        Str again = png_encode(a, &img);
        REQUIRE(png_decode(a, again, SIZE_MAX, &back, &err));
        CHECK(same_image(&img, &back));
        Str small = png_encode_palette(a, &img, 128);
        REQUIRE(png_decode(a, small, SIZE_MAX, &back, &err));
        CHECK(back.width == img.width && back.height == img.height);
        if (back.channels == img.channels) CHECK(mean_error(&img, &back) < 3);
        CHECK(colour_count(&back, 128) <= 128);
    }
    CHECK(seen >= 40);
    run_python(a, dir);
    CHECK(remove_tree(a, dir, &err));
    arena_free(a);
}

TEST(jpeg) {
    uint32_t w = 0, h = 0;
    // SOI, an APP0, a table, a fill byte, then a progressive frame of 640 by 480.
    Str jpeg = S(
        "\xff\xd8\xff\xe0\x00\x04JF\xff\xc4\x00\x03\x00\xff\xff\xc2\x00\x0b\x08\x01\xe0\x02\x80\x01\x01\x11\x00\xff\xd9");
    CHECK(jpeg_size(jpeg, &w, &h));
    CHECK_INT(w, 640);
    CHECK_INT(h, 480);
    Arena *a = arena_new();
    for (size_t cut = 0; cut < jpeg.len; cut++) {
        Str part = {arena_copy(a, jpeg.ptr, cut), cut};
        CHECK(jpeg_size(part, &w, &h) == (cut >= 27));
    }
    for (int i = 0; i < 20000; i++) {
        char *copy = arena_copy(a, jpeg.ptr, jpeg.len);
        for (int k = 0; k < 1 + i % 4; k++) copy[rnd() % jpeg.len] = (char)rnd();
        (void)jpeg_size((Str){copy, jpeg.len}, &w, &h);
        arena_reset(a);
    }
    CHECK(!jpeg_size(S("\xff\xd8\xff\xd9"), &w, &h));
    CHECK(!jpeg_size(S("\x89PNG"), &w, &h));
    arena_free(a);
}

TEST_MAIN
