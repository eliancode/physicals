// Input nobody sliced: huge and non-numbers, empty and endless files, and a loop over mutated and truncated ones. The
// sanitizers watch; the assertions hold what must stay true of any input.
#include "gcode/internal.h"
#include "test.h"
#include <math.h>

static const PrinterProfile CC2 = {.bed_mm = {256, 256, 256}, .nozzle_mm = 0.4f};

// Runs every function of the analysis and returns the report.
static GcodeReport run(Arena *a, Str gcode) {
    GcodeReport r, m;
    gcode_analyze(a, gcode, &CC2, S("PLA"), &r);
    gcode_measure(a, gcode, S("PLA"), &m);
    CHECK_INT(m.checks.len, 0);
    CHECK_INT(m.layers, r.layers);
    CHECK(r.checks.len >= 1);
    FilamentByLayer f;
    gcode_filament_by_layer(a, gcode, &f);
    filament_through(&f, 1, (OptU32){});
    filament_through(&f, UINT32_MAX, SOME(OptU32, UINT32_MAX));
    CHECK(type_to_text(a, &T_GCODE_REPORT, &r).len > 0);
    // The passing and the refusal agree.
    bool refused = false;
    list_for(const GcodeCheck, c, &r.checks) refused |= str_eq(c->name, S("every_line_read"));
    if (refused) CHECK(!report_passed(&r));
    return r;
}

TEST(empty_files) {
    static const char *const FILES[] = {"",    "\n", "\n\n\n", "\r\n",         "\r",   ";",       ";\n", "   ", "(",
                                        ")",   "*",  "N",      "N1",           "*12",  "G",       "M",   "T",   "G1",
                                        "G28", "=",  ".",      "\xef\xbb\xbf", "\xc2", "\xe2\x80"};
    Arena *a = arena_new();
    for (size_t i = 0; i < COUNT_OF(FILES); i++) {
        test_context = FILES[i];
        GcodeReport r = run(a, str_from(FILES[i]));
        CHECK(!report_passed(&r));
        CHECK_INT(r.layers, 0);
        arena_reset(a);
    }
    GcodeReport r = run(a, STR_NONE);
    CHECK(!report_passed(&r));
    arena_free(a);
}

static const char SMALL[] =
    "G28\nM190 S60\nM109 S210\nM83\n;LAYER_CHANGE\nG1 Z0.2 F1200\nG1 X100 Y100 F6000\n"
    "G1 X120 Y100 E0.7 F3000\n;LAYER_CHANGE\nM106 S255\nG1 Z0.4 F1200\nG1 X100 Y100 E0.7 F3000\n"
    "M104 S0\nM140 S0";

TEST(line_ends) {
    Arena *a = arena_new();
    // No newline at the end, one, CRLF: the same report.
    GcodeReport r = run(a, S(SMALL));
    CHECK(report_passed(&r));
    Str want = type_to_text(a, &T_GCODE_REPORT, &r);
    r = run(a, str_fmt(a, "%s\n", SMALL));
    CHECK_STR(type_to_text(a, &T_GCODE_REPORT, &r), want);
    r = run(a, str_fmt(a, "%s\r", SMALL));
    CHECK_STR(type_to_text(a, &T_GCODE_REPORT, &r), want);
    r = run(a, str_replace(a, str_fmt(a, "%s\n", SMALL), S("\n"), S("\r\n")));
    CHECK_STR(type_to_text(a, &T_GCODE_REPORT, &r), want);
    arena_free(a);
}

TEST(huge_numbers) {
    Arena *a = arena_new();
    Buf digits = {};
    buf_char(&digits, '9');
    for (int i = 0; i < 500; i++) buf_char(&digits, '9');
    buf_char(&digits, 0);
    const char *huge[] = {"1e400",
                          "-1e400",
                          "1e308",
                          "-1e308",
                          "NaN",
                          "inf",
                          "-inf",
                          "999999999999999999999999",
                          "4294967296",
                          "18446744073709551616",
                          "0.0000000000000000000000000000000000000000001",
                          digits.ptr};
    static const char *const PLACES[] = {
        "G1 X%s E1",
        "G1 Y%s Z%s E1",
        "G1 X1 E%s",
        "G1 X10 E1 F%s",
        "G91\nG1 X%s E1\nG1 X%s E1\nG1 X-%s E1",
        "G92 X%s",
        "G92 E%s\nG1 X110 E1",
        "G2 X10 Y10 I%s J%s E1",
        "M104 S%s",
        "M109 R%s",
        "M106 S%s",
        "SET_HEATER_TEMPERATURE HEATER=extruder TARGET=%s",
        "PRINT_START EXTRUDER=%s BED=%s",
        "G%s X1",
        "M%s",
        "T%s",
        "N%s G1 X1",
        "G1 X1*%s",
        "; layer_height = %s",
        "; filament used [mm] = %s",
        "; filament used [g] = %s",
        "; filament_diameter = %s",
        "; estimated printing time (normal mode) = %sd %sh",
        ";HEIGHT:%s\nG1 X110 E1",
        "; total estimated time: %ss",
    };
    for (size_t p = 0; p < COUNT_OF(PLACES); p++) {
        for (size_t h = 0; h < COUNT_OF(huge); h++) {
            Str line = str_replace(a, str_from(PLACES[p]), S("%s"), str_from(huge[h]));
            test_context = str_c(a, str_sub(line, 0, 60));
            run(a, str_fmt(a, "%s\n;LAYER_CHANGE\n%.*s\nG1 X130 E1\n", SMALL, STR_ARG(line)));
            run(a, line);
        }
        arena_reset(a);
    }
    buf_free(&digits);
    arena_free(a);
}

TEST(long_lines) {
    static const char *const PIECES[] = {"X1 ", "X",         "x1", "(",        "()", " ",   "9",    ".",   "*",
                                         ";",   "; spiral_", "=",  "\xc2\xa0", "\r", "E1e", " X 1", "A=1 "};
    static const char *const STARTS[] = {"",
                                         "G1 ",
                                         "M104 S1 ",
                                         "M117 ",
                                         ";",
                                         "; layer_height = ",
                                         "PRINT_START ",
                                         "G1 X",
                                         "SET_HEATER_TEMPERATURE ",
                                         "; estimated printing time (normal mode) = "};
    Arena *a = arena_new();
    Buf b = {};
    for (size_t s = 0; s < COUNT_OF(STARTS); s++) {
        for (size_t p = 0; p < COUNT_OF(PIECES); p++) {
            b.len = 0;
            // A marker makes it look for the spiral setting too.
            buf_fmt(&b, ";LAYER_CHANGE\n%s", STARTS[s]);
            while (b.len < 100000) buf_str(&b, str_from(PIECES[p]));
            test_context = PIECES[p];
            run(a, buf_view(&b));
            arena_reset(a);
        }
    }
    // Megabytes in one line: quadratic work would not finish.
    for (size_t p = 0; p < COUNT_OF(PIECES); p++) {
        b.len = 0;
        buf_str(&b, S(";LAYER_CHANGE\nG1 "));
        while (b.len < 4 << 20) buf_str(&b, str_from(PIECES[p]));
        test_context = PIECES[p];
        int64_t before = mono_ms();
        run(a, buf_view(&b));
        CHECK(mono_ms() - before < 10000);
        arena_reset(a);
    }
    buf_free(&b);
    arena_free(a);
}

TEST(many_layers_and_heats) {
    Arena *a = arena_new();
    Buf b = {};
    buf_str(&b, S("G28\nM190 S60\nM109 S210\nM83\n"));
    for (int i = 0; i < 100000; i++)
        buf_fmt(&b, ";LAYER_CHANGE\nM104 S210\nG1 Z%d.%d\nG1 X%d E0.1\n", i / 5, i % 5 * 2, 1 + i % 50);
    GcodeReport r = run(a, buf_view(&b));
    CHECK_INT(r.layers, 100000);
    buf_free(&b);
    arena_free(a);
}

// ---- mutated and truncated files ------------------------------------------------------------------------------------
static uint64_t state = 0x9e3779b97f4a7c15;

static size_t rnd(size_t below) {
    state ^= state << 13;
    state ^= state >> 7;
    state ^= state << 17;
    return below ? (size_t)(state % below) : 0;
}

static void mutate(Buf *b) {
    static const char *const BITS[] = {" ",
                                       "\n",
                                       "\r",
                                       ";",
                                       "(",
                                       ")",
                                       "*",
                                       "=",
                                       "\t",
                                       "G1",
                                       "G2 ",
                                       "G92",
                                       "M104 ",
                                       "M106",
                                       "N7 ",
                                       "X",
                                       "E",
                                       "e9",
                                       "-",
                                       "+",
                                       ".",
                                       "999",
                                       "nan",
                                       "1e400",
                                       "\xef\xbb\xbf",
                                       "\xc2\xa0",
                                       "\xff",
                                       "I5 J5",
                                       "R1",
                                       "P1",
                                       " F0",
                                       "G91\n",
                                       "G20\n",
                                       ";TYPE:Custom\n",
                                       ";LAYER_CHANGE\n",
                                       "SET_HEATER_TEMPERATURE HEATER=extruder TARGET="};
    for (size_t n = 1 + rnd(6); n > 0; n--) {
        size_t at = rnd(b->len + 1);
        switch (rnd(5)) {
        case 0: // one byte changed
            if (at < b->len) b->ptr[at] = (char)rnd(256);
            break;
        case 1: // a stretch removed
            if (at < b->len) {
                size_t cut = 1 + rnd(20); // drawn once: MIN evaluates its arguments twice
                cut = MIN(cut, b->len - at);
                memmove(b->ptr + at, b->ptr + at + cut, b->len - at - cut);
                b->len -= cut;
            }
            break;
        case 2: // truncated
            if (rnd(4) == 0) b->len = at;
            break;
        default: { // something inserted
            Str bit = str_from(BITS[rnd(COUNT_OF(BITS))]);
            size_t add = rnd(8) == 0 ? 1 : bit.len; // or a zero byte
            buf_reserve(b, add);
            memmove(b->ptr + at + add, b->ptr + at, b->len - at);
            if (add == bit.len)
                memcpy(b->ptr + at, bit.ptr, add);
            else
                b->ptr[at] = 0;
            b->len += add;
        }
        }
    }
}

static void fuzz(Str seed, size_t rounds, size_t window) {
    Arena *a = arena_new();
    Buf b = {};
    for (size_t i = 0; i < rounds; i++) {
        b.len = 0;
        size_t from = seed.len > window ? rnd(seed.len - window) : 0;
        buf_str(&b, str_sub(seed, from, from + window));
        mutate(&b);
        // A copy of the exact size, so that a read past the end is seen.
        char *exact = xmalloc(b.len ? b.len : 1);
        memcpy(exact, b.ptr, b.len);
        run(a, (Str){exact, b.len});
        free(exact);
        arena_reset(a);
    }
    buf_free(&b);
    arena_free(a);
}

TEST(mutated_small) { fuzz(S(SMALL), 6000, sizeof(SMALL)); }

TEST(mutated_sliced) {
    Arena *a = arena_new();
    Str seed = golden_read(a, "gcode/inputs/realistic.gcode");
    fuzz(seed, 1500, 2000);
    fuzz(str_sub(seed, 0, 4000), 1000, 4000);
    arena_free(a);
}

TEST(every_truncation) {
    Arena *a = arena_new();
    Str seed =
        S("G28\nM190 S60\nN3 M109 S210*9\nM83\n;LAYER_CHANGE\nG1 Z0.2 (up)\nG1X120Y100E0.7F3000\n"
          "SET_HEATER_TEMPERATURE HEATER=extruder TARGET=0\n; total estimated time: 2m 3s\n\xc2\xa0G1\xc2\xa0X1\r\n");
    for (size_t n = 0; n <= seed.len; n++) {
        char *exact = xmalloc(n ? n : 1);
        memcpy(exact, seed.ptr, n);
        run(a, (Str){exact, n});
        free(exact);
        arena_reset(a);
    }
    arena_free(a);
}

TEST_MAIN
