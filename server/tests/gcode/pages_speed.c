// Large generated files. Prints MB/s; meaningful in a release build (make MODE=release run-gcode T=pages_speed).
#include "gcode/gcode.h"
#include "test.h"

static void report(const char *what, size_t bytes, size_t pages, int64_t ms) {
    printf("     %s: %.1f MB, %zu pages, %lld ms, %.0f MB/s\n", what, (double)bytes / 1e6, pages, (long long)ms,
           (double)bytes / 1e3 / (double)MAX(ms, 1));
}

TEST(a_large_gcode_file) {
    Buf b = {};
    buf_str(&b, S("M83\n"));
    for (int layer = 0; layer < 400; layer++) {
        buf_fmt(&b, ";LAYER_CHANGE\n;Z:%.2f\nG1 Z%.2f F600\n;TYPE:Outer wall\n", (layer + 1) * 0.2, (layer + 1) * 0.2);
        for (int i = 0; i < 2000; i++)
            buf_fmt(&b, "G1 X%.3f Y%.3f E0.01234\n", 100 + (i % 97) * 0.517, 100 + (i % 89) * 0.433);
    }
    Arena *a = arena_new();
    PageList pages;
    int64_t from = mono_ms();
    gcode_pages(a, buf_view(&b), &pages);
    report("G-code", b.len, pages.len, mono_ms() - from);
    CHECK(pages.len > 1);
    for (size_t i = 0; i < pages.len; i++) CHECK(pages.items[i].len > 0);
    arena_free(a);
    buf_free(&b);
}

TEST(a_large_binary_and_ascii_stl) {
    enum { TRIANGLES = 200000 };
    Buf b = {}, text = {};
    static const char header[80] = "binary";
    buf_add(&b, header, 80);
    uint32_t count = TRIANGLES;
    buf_add(&b, &count, 4);
    buf_str(&text, S("solid big\n"));
    for (int t = 0; t < TRIANGLES; t++) {
        float record[12] = {};
        for (int k = 3; k < 12; k++) record[k] = (float)((t + k) % 2500) * 0.1017f;
        buf_add(&b, record, sizeof(record));
        buf_add(&b, "\0\0", 2);
        for (int v = 0; v < 3; v++)
            buf_fmt(&text, "vertex %.4f %.4f %.4f\n", (double)record[3 + v * 3], (double)record[4 + v * 3],
                    (double)record[5 + v * 3]);
    }
    const Str inputs[] = {buf_view(&b), buf_view(&text)};
    for (int i = 0; i < 2; i++) {
        Arena *a = arena_new();
        PageList pages;
        Err err = {};
        int64_t from = mono_ms();
        CHECK(stl_pages(a, inputs[i], &pages, &err));
        report(i ? "ASCII STL" : "binary STL", inputs[i].len, pages.len, mono_ms() - from);
        CHECK_INT(pages.len, TRIANGLES / 2500);
        arena_free(a);
    }
    buf_free(&b);
    buf_free(&text);
}

TEST_MAIN
