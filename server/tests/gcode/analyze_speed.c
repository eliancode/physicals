// How fast the analysis reads a big file. Build it for release for a meaningful number:
// `make MODE=release run-gcode T=analyze_speed`.
#include "gcode/gcode.h"
#include "test.h"

TEST(a_big_file) {
    Arena *a = arena_new();
    Buf b = {};
    buf_str(&b, S("G28\nM190 S60\nM109 S210\nM83\n"));
    // What OrcaSlicer writes: mostly short relative extrusion moves with three decimals.
    for (int layer = 1; b.len < 50 << 20; layer++) {
        buf_fmt(&b, ";LAYER_CHANGE\n;Z:%d.%02d\n;HEIGHT:0.2\nG92 E0\nM73 P1 R10\nG1 Z%d.%02d F1200\n;TYPE:Outer wall\n",
                layer / 5, layer % 5 * 20, layer / 5, layer % 5 * 20);
        for (int i = 0; i < 2000; i++) {
            buf_fmt(&b, "G1 X%d.%03d Y%d.%03d E.0%04d\n", 100 + i % 50, i * 7 % 1000, 100 + i % 37, i * 13 % 1000,
                    1000 + i % 9000);
        }
    }
    buf_str(&b, S("M104 S0\nM140 S0\n"));
    PrinterProfile p = {.bed_mm = {256, 256, 25600}, .nozzle_mm = 0.4f};
    for (int round = 0; round < 3; round++) {
        arena_reset(a);
        GcodeReport r;
        int64_t before = mono_ms();
        gcode_analyze(a, buf_view(&b), &p, S("PLA"), &r);
        int64_t took = mono_ms() - before;
        printf("     %.1f MB in %lld ms (%.0f MB/s), %u layers\n", b.len / 1048576.0, (long long)took,
               b.len / 1048576.0 / (took ? took : 1) * 1000.0, r.layers);
        list_for(const GcodeCheck, c, &r.checks) CHECK(!str_eq(c->name, S("every_line_read")));
    }
    buf_free(&b);
    arena_free(a);
}

TEST_MAIN
