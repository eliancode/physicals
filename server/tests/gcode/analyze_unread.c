// No line is skipped in silence: moves off the bed fail a check however they are spelled, lines that cannot be read
// are refused, and everything real printers' files hold still passes.
#include "gcode/internal.h"
#include "test.h"
#include <dirent.h>

#define UNREAD "every_line_read"

// A small file that passes every check with PLA on a 256 mm printer. `extra` goes after the part's last extrusion.
static const char HEAD[] =
    "G28\nM190 S60\nM109 S210\nM83\n;LAYER_CHANGE\n;Z:0.2\n;HEIGHT:0.2\nG1 Z0.2 F1200\n"
    "G1 X100 Y100 F6000\nG1 X120 Y100 E0.7 F3000\n;LAYER_CHANGE\n;Z:0.4\n;HEIGHT:0.2\nM106 S255\n"
    "G1 Z0.4 F1200\nG1 X100 Y100 E0.7 F3000\n";
static const char TAIL[] = "M104 S0\nM140 S0\n";

static GcodeReport run(Arena *a, Str extra) {
    PrinterProfile p = {.bed_mm = {256, 256, 256}, .nozzle_mm = 0.4f, .preset_family = S("elegoo-cc2")};
    Buf b = {};
    buf_str(&b, S(HEAD));
    buf_str(&b, extra);
    buf_char(&b, '\n');
    buf_str(&b, S(TAIL));
    GcodeReport r;
    gcode_analyze(a, buf_take(&b, a), &p, S("PLA"), &r);
    return r;
}

static const GcodeCheck *check_named(const GcodeReport *r, const char *name) {
    list_for(const GcodeCheck, c, &r->checks) {
        if (str_eq(c->name, str_from(name))) return c;
    }
    return nullptr;
}

static bool failed(const GcodeReport *r, const char *name) {
    const GcodeCheck *c = check_named(r, name);
    return c && !c->ok;
}

TEST(the_small_file_passes) {
    Arena *a = arena_new();
    GcodeReport r = run(a, S(""));
    CHECK(report_passed(&r));
    CHECK_INT(r.checks.len, 13);
    arena_free(a);
}

// Read like the normal spelling: the head goes to X 999 while extruding, and fits_bed says so.
TEST(off_the_bed_and_read) {
    static const char *const SPELLINGS[] = {
        "G1 X999 Y100 E5",
        "g1 x999 y100 e5",
        "G01 X999 E5",
        "g00 x999 e5",
        "G0001 X999 E5",
        "G1X999E5",
        "g1x999y100e5",
        "G1 X 999 E 5",
        "G 1 X999 E5",
        "G1.0 X999 E5",
        "G1. X999 E5",
        "N7 G1 X999 E5",
        "N7G1X999E5",
        "n007 g01x999e5",
        "G1 X999 E5*33",
        "G1 X999 E5 *33",
        "N7 G1 X999 E5*101",
        "N7G1X999E5*101",
        "G1 X999 E5 ; comment",
        "G1 X999 E5 (slow)",
        "(go) G1 X999 E5",
        "G1(x)X999 E5",
        "G1 X+999 E5",
        "G1 X999. E5",
        "G1 X999.000 E5",
        "G1 X00999 E5",
        "G1\tX999\tE5",
        "G1\xc2\xa0X999 E5",
        "  \t G1   X999   E5",
        "G1 E5 X999",
        "G1 X999 E5\r",
        "G1 X-900 E5",
        "G1X999Y100E.5F3000",
        "G2 X999 Y100 I450 J0 E5",
        "G3 X100 Y100 I450 J0 E5",
        "G3 Z0.4 I450 J0 P1 E5",
    };
    Arena *a = arena_new();
    for (size_t i = 0; i < COUNT_OF(SPELLINGS); i++) {
        test_context = SPELLINGS[i];
        GcodeReport r = run(a, str_from(SPELLINGS[i]));
        CHECK(!report_passed(&r));
        CHECK(failed(&r, "fits_bed"));
        CHECK(!check_named(&r, UNREAD));
        arena_reset(a);
    }
    test_context = "relative";
    GcodeReport r = run(a, S("G91\nG1 X900 E5\nG90"));
    CHECK(failed(&r, "fits_bed"));
    test_context = "other axes";
    r = run(a, S("G1 Y999 E5"));
    CHECK(failed(&r, "fits_bed"));
    r = run(a, S("G1 Y-2 E5"));
    CHECK(failed(&r, "fits_bed"));
    r = run(a, S("G1 X110 Z999 E5"));
    CHECK(failed(&r, "fits_height"));
    arena_free(a);
}

#define TEXT(s) {s, sizeof(s) - 1}

// Lines nobody can be sure about. Each must fail the check, whatever the other checks say.
TEST(off_the_bed_and_refused) {
    static const Str SPELLINGS[] = {
        TEXT("G1 X=999 E5"),
        TEXT("G1 X999*33 Y100 E5"),
        TEXT("G1 X999,0 E5"),
        TEXT("G1 X999mm E5"),
        TEXT("G1 X0x3E7 E5"),
        TEXT("G1 X999 X10 E5"),
        TEXT("G1 X10 X999 E5"),
        TEXT("G1 X9.99e2 E5"),
        TEXT("G1 X999e-3 E5"),
        TEXT("G1 X1e3 E5"),
        TEXT("G1 X999E5"),
        TEXT("G1 X(999) E5"),
        TEXT("G1 (X999) E5"),
        TEXT("G1 X10 (X999) E5"),
        TEXT("G1 X999 E5 (open"),
        TEXT("G1 X(9)99 E5"),
        TEXT("\xef\xbb\xbfG1 X999 E5"),
        TEXT("M117 x\rG1 X999 E5"),
        TEXT("; c\rG1 X999 E5"),
        TEXT("G28\rG1 X999 E5"),
        TEXT("G1 X999 E5\0"),
        TEXT("\0G1 X999 E5"),
        TEXT("G1\0X999 E5"),
        TEXT("G1\x1cX999 E5"),
        TEXT("G90 G1 X999 E5"),
        TEXT("G28 G1 X999 E5"),
        TEXT("G21 G1 X999 E5"),
        TEXT("G4 M104 S300"),
        TEXT("G1 G1 X999 E5"),
        TEXT("M104 S200 G1 X999"),
        TEXT("G1.1 X999 E5"),
        TEXT("G5 X999 Y1 I1 J1 E5"),
        TEXT("G6 X999 E5"),
        TEXT("G53 G1 X999 E5"),
        TEXT("G20"),
        TEXT("G38.2 X999"),
        TEXT("G92.1"),
        TEXT("G90.1"),
        TEXT("G18"),
        TEXT("G19"),
        TEXT("G28.1"),
        TEXT("G54"),
        TEXT("G2 X10 Y10 R999 E5"),
        TEXT("G1 X999 E5 U3"),
        TEXT("G1 XNaN E5"),
        TEXT("G1 Xinf E5"),
        TEXT("G1 X-infinity E5"),
        TEXT("G1 X E5"),
        TEXT("G1 X- E5"),
        TEXT("G1 X--999 E5"),
        TEXT("G1 X- 999 E5"),
        TEXT("G1 X9 99 E5"),
        TEXT("X999 Y100 E5"),
        TEXT("999"),
        TEXT("%"),
        TEXT("/G1 X999 E5"),
        TEXT("\"G1 X999 E5\""),
        TEXT("-G1 X999 E5"),
        TEXT("G"),
        TEXT("G X999 E5"),
        TEXT("G-1 X999 E5"),
        TEXT("g+1 X999 E5"),
        TEXT("N 7 G1 X999 E5"),
        TEXT("N7.5 G1 X999 E5"),
        TEXT("G4294967297 X999"),
        TEXT("M4294967400 S200"),
        TEXT("move to 999"),
        TEXT("\xc3\xbc G1 X999"),
    };
    Arena *a = arena_new();
    for (size_t i = 0; i < COUNT_OF(SPELLINGS); i++) {
        test_context = str_c(a, SPELLINGS[i]);
        GcodeReport r = run(a, SPELLINGS[i]);
        CHECK(!report_passed(&r));
        CHECK(failed(&r, UNREAD));
        arena_reset(a);
    }
    arena_free(a);
}

TEST(numbers_that_are_not_numbers) {
    static const char *const LINES[] = {
        "G1 X1e400 E5",
        "G1 Xnan E5",
        "G1 X110 Einf",
        "M104",
        "M109",
        "M104 S",
        "M104 T0",
        "M104 SNaN",
        "M109 Sinf",
        "M140 S1e999",
        "M190 Sx",
        "M104 S200 S0",
        "M109 S2e2",
        "M140 S60 S",
        "M190 R",
        "M106 S",
        "M106 Sx",
        "M106 P S0",
        "M107 P=1",
        "G92 X",
        "G92 E0x",
        "M104 S210,5",
        "M104 S=210",
        "SET_HEATER_TEMPERATURE",
        "SET_HEATER_TEMPERATURE HEATER=extruder",
        "SET_HEATER_TEMPERATURE TARGET=200",
        "SET_HEATER_TEMPERATURE HEATER=extruder TARGET=",
        "SET_HEATER_TEMPERATURE HEATER=extruder TARGET=nan",
        "SET_HEATER_TEMPERATURE HEATER=extruder TARGET=0 TARGET=300",
        "SET_HEATER_TEMPERATURE HEATER=\"extruder\" TARGET=300",
        "SET_HEATER_TEMPERATURE HEATER = extruder TARGET = 300",
        "SET_HEATER_TEMPERATURE HEATER=extruder 300",
    };
    Arena *a = arena_new();
    for (size_t i = 0; i < COUNT_OF(LINES); i++) {
        test_context = LINES[i];
        GcodeReport r = run(a, str_from(LINES[i]));
        CHECK(!report_passed(&r));
        CHECK(failed(&r, UNREAD));
        arena_reset(a);
    }
    // 400 digits are not finite either.
    Buf b = {};
    buf_str(&b, S("G1 X1"));
    for (int i = 0; i < 400; i++) buf_char(&b, '0');
    buf_str(&b, S(" E5"));
    GcodeReport r = run(a, buf_view(&b));
    CHECK(failed(&r, UNREAD));
    buf_free(&b);
    // Heat that is read, however spelled.
    r = run(a, S("m0104 s300"));
    CHECK(failed(&r, "heaters_off_at_end") == false); // switched off again by the end
    r = run(a, S("N5M0109S300*7\nG1 X110 E1"));
    CHECK(failed(&r, "nozzle_temp"));
    CHECK(!check_named(&r, UNREAD));
    r = run(a, S("set_heater_temperature heater=Extruder target=3e2\nG1 X110 E1"));
    CHECK(failed(&r, "nozzle_temp"));
    CHECK(!check_named(&r, UNREAD));
    arena_free(a);
}

// Commands that could move or heat in ways the analysis does not follow, or that it does not know.
TEST(unknown_commands_are_refused) {
    static const char *const LINES[] = {
        "M42 P4 S255",
        "M303 E0 S250",
        "M206 X-500",
        "M218 T0 X500",
        "M428",
        "M23 other.gco",
        "M24",
        "M32 other.gco",
        "M98 P1",
        "M808 L3",
        "M997",
        "M502",
        "M112",
        "M999",
        "M104.1 S300",
        "M109.5 S0",
        "G30 X999",
        "G34",
        "G60",
        "G61 X",
        "G425",
        "G76",
        "SET_GCODE_OFFSET X=500",
        "SET_KINEMATIC_POSITION X=0",
        "FORCE_MOVE STEPPER=stepper_x DISTANCE=500",
        "MANUAL_STEPPER STEPPER=x MOVE=500",
        "SET_PIN PIN=heater VALUE=1",
        "SET_SERVO SERVO=s ANGLE=90",
        "SAVE_CONFIG",
        "RUN_SHELL_COMMAND CMD=x",
        "FIRMWARE_RESTART",
        "MY_MACRO",
        "HELLO",
        "BED_MESH_CALIBRATEX",
        "UNLOAD_TOOLS",
        "T-1",
        "M",
    };
    Arena *a = arena_new();
    for (size_t i = 0; i < COUNT_OF(LINES); i++) {
        test_context = LINES[i];
        GcodeReport r = run(a, str_from(LINES[i]));
        CHECK(!report_passed(&r));
        CHECK(failed(&r, UNREAD));
        arena_reset(a);
    }
    arena_free(a);
}

TEST(known_commands_pass) {
    static const char *const LINES[] = {
        "",
        "   \t ",
        "(a comment)",
        "( another ) ; one",
        "\xef\xbb\xbf; a comment after a byte order mark",
        "\xef\xbb\xbf",
        "; G1 X999 E5",
        "N12",
        "N12*34",
        "G4 S10",
        "G10",
        "G11",
        "G17",
        "G21",
        "G28 X",
        "G28 Z P0 T300",
        "G28.14 R0",
        "G29 A1 X10 Y10 I50 J50",
        "G29.1 Z-0.02",
        "G39.3 S1",
        "G80",
        "G90\nM83",
        "G130 O0 X100 Y-0.2 Z0.6 F1 L40 E12 D4",
        "G150.3",
        "G180 S9",
        "G380 S2 Z30 F1200",
        "G392 S0",
        "G2814 Z0.32",
        "G92 E0",
        "M0",
        "M17 X0.7 Y0.9 Z0.5",
        "M17 S",
        "M18 X Y Z",
        "M73 P50 R3",
        "M73.2   R1.0",
        "M84",
        "M104 S0 T1 A",
        "M106 P3 N25 G5",
        "M106 P5 R A125 B10 C5",
        "M107 P2",
        "M115 U6.3.0+10073",
        "M117 Layer 3/20: (printing) *now* \"here\"",
        "M141 S0",
        "M190 S60 A",
        "M204 S2000",
        "M220 S100",
        "M221 S100",
        "M400",
        "M486 S0",
        "M572 S0.02",
        "M600",
        "M622.1 S0",
        "M624 AQAAAAAAAAA=",
        "M625",
        "M862.3 P \"COREONE\"",
        "M862.6 P\"Input shaper\"",
        "M900 K0.07",
        "M981 S1 P20000",
        "M991 S0 P3",
        "M1002 set_filament_type:UNKNOWN",
        "M1002 gcode_claim_action : 2",
        "M5001 G92 E0",
        "M6211 A1 L200 T0 Q210 R210 S210",
        "T0",
        "T1000",
        "T65535",
        "T0 H1",
        "BED_MESH_CALIBRATE mesh_min=100,100 mesh_max=156,156 ALGORITHM=bicubic",
        "EXCLUDE_OBJECT_DEFINE NAME=cube_0 CENTER=128,128 POLYGON=[[118,118],[138,118]]",
        "EXCLUDE_OBJECT_START NAME=cube_0",
        "exclude_object_end name=cube_0",
        "PAUSE",
        "SET_PRINT_STATS_INFO TOTAL_LAYER=20 CURRENT_LAYER=1",
        "SET_VELOCITY_LIMIT ACCEL=500",
        "SET_PRESSURE_ADVANCE ADVANCE=0.02",
        "TIMELAPSE_TAKE_FRAME",
        "UNLOAD_T0",
        "UNLOAD_FILAMENT T=1",
        "_ON_LAYER_CHANGE LAYER=2",
    };
    Arena *a = arena_new();
    for (size_t i = 0; i < COUNT_OF(LINES); i++) {
        test_context = LINES[i];
        GcodeReport r = run(a, str_from(LINES[i]));
        const GcodeCheck *c = check_named(&r, UNREAD);
        if (c) CHECK_FAILED("refused: %.*s", STR_ARG(c->detail));
        CHECK(report_passed(&r));
        arena_reset(a);
    }
    arena_free(a);
}

TEST(the_detail_says_where) {
    Arena *a = arena_new();
    GcodeReport r = run(a, S("  G1 X=999 E5 ; why"));
    const GcodeCheck *c = check_named(&r, UNREAD);
    REQUIRE(c);
    CHECK_STR(
        c->detail,
        S("Line 17 cannot be read for certain (a number or parameter is malformed): `G1 X=999 E5 ; why`. What the printer would do there is unknown."));
    CHECK(str_eq(r.checks.items[r.checks.len - 1].name, S(UNREAD))); // last, after the thirteen
    CHECK_INT(r.checks.len, 14);

    // Only the start of a long line, and no control characters.
    r = run(
        a,
        S("HELLO\x01\x02 aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\nHELLO\nHELLO"));
    c = check_named(&r, UNREAD);
    REQUIRE(c);
    CHECK(str_has(c->detail, S("`HELLO?? aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa…`")));
    CHECK(str_has(c->detail, S("Lines like this in the file: 3.")));
    CHECK(c->detail.len < 250);

    // A file without a part says both.
    PrinterProfile p = {.bed_mm = {256, 256, 256}, .nozzle_mm = 0.4f};
    gcode_analyze(a, S("G1X999,E5"), &p, S("PLA"), &r);
    CHECK_INT(r.checks.len, 2);
    CHECK(failed(&r, "prints_something"));
    CHECK(failed(&r, UNREAD));
    arena_free(a);
}

// ---- every command the printers' presets write ----------------------------------------------------------------------
// Fills in a template: `{if}` chains keep their first or their last branch, other expressions and variables become 1.
static Str fill(Arena *a, Str t, bool last_branch) {
    Buf b = {};
    bool keep[16] = {true}, done[16] = {};
    int depth = 0;
    for (size_t i = 0; i < t.len; i++) {
        char ch = t.ptr[i];
        if (ch != '{' && ch != '[') {
            if (keep[depth]) buf_char(&b, ch);
            continue;
        }
        char close = ch == '{' ? '}' : ']';
        size_t end = i + 1;
        for (int open = 1; end < t.len; end++) {
            open += t.ptr[end] == ch;
            open -= t.ptr[end] == close;
            if (!open) break;
        }
        Str inside = str_trim(str_sub(t, i + 1, end));
        i = end;
        if (ch == '[') {
            if (keep[depth]) buf_char(&b, '1');
            continue;
        }
        bool opens = str_starts(inside, S("if ")) || str_starts(inside, S("if(")),
             next = str_starts(inside, S("elsif")) || str_eq(inside, S("else")), closes = str_eq(inside, S("endif"));
        if (opens && depth < 15) {
            bool outer = keep[depth++];
            keep[depth] = outer && !last_branch;
            done[depth] = keep[depth];
        } else if (next && depth) {
            bool is_last = str_eq(inside, S("else"));
            keep[depth] = keep[depth - 1] && last_branch && is_last && !done[depth];
        } else if (closes && depth) {
            depth--;
        } else if (keep[depth] && !str_starts(inside, S("local ")) && !str_starts(inside, S("global "))) {
            buf_char(&b, '1');
        }
    }
    return buf_take(&b, a);
}

static void template_lines(Arena *a, Str text, const char *where, size_t *lines) {
    Buf scratch = {};
    for (int last = 0; last < 2; last++) {
        Str filled = fill(a, text, last);
        for (Str rest = filled, line; str_next_line(&rest, &line);) {
            Str code, comment;
            str_cut(line, S(";"), &code, &comment);
            Command c;
            gcode_read_command(code, &scratch, &c);
            test_checks++;
            (*lines)++;
            if (c.unread) CHECK_FAILED("%s: %s: %.*s", where, c.unread, STR_ARG(line));
        }
    }
    buf_free(&scratch);
}

TEST(printer_presets) {
    Arena *a = arena_new();
    DIR *dir = opendir("presets");
    REQUIRE(dir);
    size_t files = 0, lines = 0;
    for (struct dirent *d; (d = readdir(dir));) {
        if (d->d_name[0] == '.' || d->d_type != DT_DIR) continue;
        Str folder = str_fmt(a, "presets/%s", d->d_name);
        DIR *inner = opendir(folder.ptr);
        REQUIRE(inner);
        for (struct dirent *f; (f = readdir(inner));) {
            if (!str_ends(str_from(f->d_name), S(".json"))) continue;
            Str path = str_fmt(a, "%s/%s", folder.ptr, f->d_name), text;
            Json preset;
            Err err = {};
            if (!file_read(a, path, SIZE_MAX, &text, &err) || !json_parse(a, text, &preset, &err))
                die("%.*s", STR_ARG(err.msg));
            files++;
            for (size_t i = 0; preset.type == J_OBJ && i < preset.obj.len; i++) {
                Str key = preset.obj.fields[i].key;
                const Json *v = &preset.obj.fields[i].value;
                if (!str_has(key, S("gcode")) || str_eq(key, S("gcode_flavor"))) continue;
                for (size_t n = 0; n < (v->type == J_ARR ? v->arr.len : 1); n++) {
                    Str t = json_str(v->type == J_ARR ? json_at(v, n) : v);
                    // Switches such as `gcode_comments` hold "0" or "1".
                    if (str_is_some(t) && t.len > 1) template_lines(a, t, path.ptr, &lines);
                }
            }
        }
        closedir(inner);
        arena_reset(a);
    }
    closedir(dir);
    printf("     %zu preset files, %zu lines\n", files, lines);
    CHECK(files > 300 && lines > 5000);
    arena_free(a);
}

TEST_MAIN
