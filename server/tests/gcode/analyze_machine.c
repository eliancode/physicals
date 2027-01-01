// Where the machine really is after G92 renamed the head's position, and heating outside the print.
#include "gcode/internal.h"
#include "test.h"

#define UNREAD "every_line_read"

// A small file that passes every check with PLA on a 256 mm printer. It ends with the head at X 100, Y 100, Z 0.4.
static const char HEAD[] =
    "G28\nM190 S60\nM109 S210\nM83\n;LAYER_CHANGE\n;Z:0.2\n;HEIGHT:0.2\nG1 Z0.2 F1200\n"
    "G1 X100 Y100 F6000\nG1 X120 Y100 E0.7 F3000\n;LAYER_CHANGE\n;Z:0.4\n;HEIGHT:0.2\nM106 S255\n"
    "G1 Z0.4 F1200\nG1 X100 Y100 E0.7 F3000\n";
static const char OFF[] = "M104 S0\nM140 S0\n";

typedef struct Want {
    const char *lines;
    const char *fails; // the one check that fails; null when the file passes
    const char *says;  // part of its detail
} Want;

static void check(const char *before, const char *head, const char *during, const char *after, const Want *w) {
    Arena *a = arena_new();
    PrinterProfile p = {.bed_mm = {256, 256, 256}, .nozzle_mm = 0.4f, .preset_family = S("elegoo-cc2")};
    Str text = str_fmt(a, "%s%s%s\n%s%s\n", before, head, during, OFF, after);
    GcodeReport r;
    gcode_analyze(a, text, &p, S("PLA"), &r);
    test_context = w->lines;
    bool named = false;
    list_for(const GcodeCheck, c, &r.checks) {
        bool wanted = w->fails && str_eq(c->name, str_from(w->fails));
        named |= wanted;
        if (c->ok == wanted)
            CHECK_FAILED("%.*s is %s: %.*s", STR_ARG(c->name), c->ok ? "ok" : "not ok", STR_ARG(c->detail));
        else if (wanted && !str_has(c->detail, str_from(w->says)))
            CHECK_FAILED("%.*s says: %.*s", STR_ARG(c->name), STR_ARG(c->detail));
        test_checks++;
    }
    CHECK(named == (w->fails != nullptr));
    test_context = "";
    arena_free(a);
}

// After the part's last extrusion, before the heaters go off.
static void during(const Want *cases, size_t count) {
    for (size_t i = 0; i < count; i++) check("", HEAD, cases[i].lines, "", &cases[i]);
}

// After everything, heaters off included.
static void after(const Want *cases, size_t count) {
    for (size_t i = 0; i < count; i++) check("", HEAD, "", cases[i].lines, &cases[i]);
}

TEST(a_shift_moves_the_bounds) {
    static const Want CASES[] = {
        // X 100 is renamed to 0, so X 200 is 300 mm on a 256 mm bed.
        {"G92 X0\nG1 X200 E0.7", "fits_bed", "X 100.0 to 300.0"},
        {"g92x0\ng1x200e0.7", "fits_bed", "300.0"},
        {"N5 G92 X0*91\nG1 X200 E0.7", "fits_bed", "300.0"},
        {"G92 X0\nG91\nG1 X200 E0.7", "fits_bed", "300.0"},
        {"G92 Y0\nG1 Y200 E0.7", "fits_bed", "Y 100.0 to 300.0"},
        {"G92 X0\nG1 X10\nG92 X0\nG1 X150 E0.7", "fits_bed", "260.0"}, // two shifts add up
        {"G92 X1000\nG1 X1010 E0.7", nullptr, nullptr},                // the machine goes to X 110
        {"G92 X-150\nG2 X-140 Y100 I5 J0 E0.7", nullptr, nullptr},
        {"G92 X-150\nG2 X10 Y100 I80 J0 E0.7", "fits_bed", "260.0"}, // the machine ends at X 260
        {"G92 Z0\nG1 X110 Z256 E0.7", "fits_height", "256.40"},
        {"G92 E0\nG1 X200 E0.7", nullptr, nullptr},
        // Travel is not judged, as before.
        {"G92 X0\nG1 X200", nullptr, nullptr},
    };
    during(CASES, COUNT_OF(CASES));
}

TEST(homing_ends_a_shift) {
    static const Want CASES[] = {
        {"G92 X0\nG28\nG1 X200 Y100 E0.7", nullptr, nullptr},
        {"G92 X0\nG28 X\nG1 X200 E0.7", nullptr, nullptr},
        {"G92 X0\nG28 X T300\nG1 X200 E0.7", nullptr, nullptr},
        {"G92 X0\ng28xy\nG1 X200 E0.7", nullptr, nullptr},
        {"G92 X0\nG28 Y\nG1 X200 E0.7", "fits_bed", "300.0"},
        {"G92 X0\nG28 Z P0 T300\nG1 X200 E0.7", "fits_bed", "300.0"},
    };
    during(CASES, COUNT_OF(CASES));
}

// Where the head is cannot be known, so neither can what a new name for it means.
TEST(a_shift_from_nowhere_is_refused) {
    static const Want CASES[] = {
        {"G28\nG92 X0", UNREAD, "position is unknown"},
        {"G28 X\nG92 X0", UNREAD, "position is unknown"},
        {"G28\nG91\nG1 X10\nG92 X0", UNREAD, "position is unknown"},
        {"G29\nG92 Z0", UNREAD, "position is unknown"},
        {"T1\nG92 X0", UNREAD, "position is unknown"},
        {"PAUSE\nG92 X0", UNREAD, "position is unknown"},
        {"G10\nG92 X0", UNREAD, "position is unknown"},
        {"G92", UNREAD, "names no axis"},
        {"G92 ; reset", UNREAD, "names no axis"},
        {"G92 X99999999999", UNREAD, "further than any printer"},
        {"G92 X0\nPRINT_START EXTRUDER=210 BED=60", UNREAD, "follows a G92 shift"},
    };
    during(CASES, COUNT_OF(CASES));
    static const Want FINE[] = {
        {"G29\nG90\nG1 X100 Y100\nG92 X100", nullptr, nullptr},
        {"M204 S500\nG4 P100\nG92 X100", UNREAD, "position is unknown"},
        {"G4 P100\nG92 X100", nullptr, nullptr},
    };
    during(FINE, COUNT_OF(FINE));
    static const Want BEFORE_HOMING = {"G92 X0", UNREAD, "Line 1 "};
    check("G92 X0\n", HEAD, "", "", &BEFORE_HOMING);
    static const Want HOMED_NOT_MOVED = {"G28 then G92", UNREAD, "Line 2 "};
    check("G28\nG92 Z0\n", HEAD, "", "", &HOMED_NOT_MOVED);
}

TEST(heating_after_the_print_counts) {
    static const Want DURING[] = {
        {"M104 S300", "nozzle_temp", "(after the print) heats the nozzle to 300"},
        {"M109 R260", "nozzle_temp", "260"},
        {"M140 S120", "bed_temp", "(after the print) heats the bed to 120"},
        {"SET_HEATER_TEMPERATURE HEATER=extruder TARGET=300", "nozzle_temp", "300"},
        {"M104 S240\nM140 S70", nullptr, nullptr}, // the window's top
    };
    during(DURING, COUNT_OF(DURING));
    static const Want AFTER[] = {
        {"PRINT_START EXTRUDER=210 BED=60", "heaters_off_at_end", "(a start macro) switches a heater on again"},
        {"PRINT_START", "heaters_off_at_end", "(a start macro)"},
        {"G9111 bedTemp=60 extruderTemp=210", "heaters_off_at_end", "(a start macro)"},
        {"START_PRINT EXTRUDER_TEMP=210 BED_TEMP=60\nM104 S0\nM140 S0", nullptr, nullptr},
        {"START_PRINT EXTRUDER_TEMP=300 BED_TEMP=60\nM104 S0\nM140 S0", "nozzle_temp", "(a start macro) heats"},
        {"PRINT_START BED=110\nTURN_OFF_HEATERS", "bed_temp", "(a start macro) heats the bed to 110"},
        {"PRINT_END", nullptr, nullptr},
        {"PRINT_END\nM104 S0", nullptr, nullptr},
        {"PRINT_END\nM104 S210", "heaters_off_at_end", "(after PRINT_END)"},
        {"END_PRINT\nM190 S60", "heaters_off_at_end", "(after PRINT_END)"},
        {"PRINT_END\nPRINT_START", "heaters_off_at_end", "(a start macro)"},
        {"PRINT_END\nM104 S300\nM104 S0", "nozzle_temp", "300"},
    };
    after(AFTER, COUNT_OF(AFTER));
}

// A start macro's temperatures count wherever it stands. Plain commands before the first layer do not: stock Bambu
// files flush PLA at 250 to 290 °C there.
TEST(heating_before_the_print) {
    static const Want HOT_MACRO = {"hot macro", "nozzle_temp", "Line 1 (a start macro) heats the nozzle to 300"};
    check("PRINT_START EXTRUDER=300 BED=60\n", HEAD, "", "", &HOT_MACRO);
    static const Want FLUSH = {"flush", nullptr, nullptr};
    check("M109 S250\nM140 S115\n", HEAD, "", "", &FLUSH);
}

TEST_MAIN
