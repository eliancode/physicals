// The analysis against what the Rust crate returned (tests/golden/gcode). Where the C analysis refuses a line the Rust
// code skipped in silence, ignored what a G92 did to the head's position or ignored heating outside the print, the
// case is listed in EXCEPTIONS with what it gives now.
#include "gcode/internal.h"
#include "test.h"
#include <math.h>

#define CHECK_NAME "every_line_read"

// ---- the documented exceptions --------------------------------------------------------------------------------------
typedef enum Change {
    KEPT,         // Rust's numbers
    RESPELLED,    // the numbers of the normal spelling: `pairs` of what to replace with what make it
    SAME_AS_GOOD, // and that spelling is the good small file, byte for byte
    OFF_BED,      // and it now fails fits_bed
} Change;
typedef struct Exception {
    const char *id;
    const char *why; // of the added every_line_read check; null when every line is read
    const char *pairs[8];
    Change change;
    const char *now[12]; // what of the Rust report's text is different now, in pairs
    bool fails_now;      // Rust passed it
} Exception;

static const Exception EXCEPTIONS[] = {
    // Read like the normal spelling: the file means the same as the good small file.
    {"parse_line_numbers_and_checksums", nullptr, {}, SAME_AS_GOOD},
    {"parse_checksum_on_word", nullptr, {"*12", ""}, SAME_AS_GOOD},
    {"parse_checksum_on_command", nullptr, {"*18", ""}, SAME_AS_GOOD},
    {"parse_no_spaces", nullptr, {"G1X120Y100E0.7F3000", "G1 X120 Y100 E0.7 F3000"}, SAME_AS_GOOD},
    {"parse_g00_g01_not_recognised", nullptr, {"G01 ", "G1 "}, SAME_AS_GOOD},
    {"parse_g1_point_0", nullptr, {"G1.0 ", "G1 "}, SAME_AS_GOOD},
    // The moves Rust did not see: 700 mm off the bed, and the file passed all 13 checks.
    {"parse_unseen_move_0", nullptr, {"G01 X999", "G1 X999"}, OFF_BED},
    {"parse_unseen_move_1", nullptr, {"G1X999Y100E5", "G1 X999 Y100 E5"}, OFF_BED},
    {"parse_unseen_move_2", nullptr, {"N7 G1", "G1"}, OFF_BED},
    // Spellings that are read now, next to lines that are refused.
    {"preview_command_numbers", "not a G-code command", {"G01 ", "G1 ", "G1.0 ", "G1 ", "G002 ", "G2 "}, RESPELLED},
    {"preview_zero_padded_modes", nullptr, {"G091", "G91", "M083", "M83", "G090", "G90", "M082", "M82"}, RESPELLED},
    {"preview_words", "given twice", {"G1X30", "G1 X30"}, RESPELLED},
    // Rust's numbers and checks, and one check more that fails.
    {"test_non_finite", "malformed", {}, KEPT},
    {"test_preview_bom", "not a G-code command", {}, KEPT},
    {"parse_cr_only", "carriage return", {}, KEPT},
    {"parse_unseen_move_3", "malformed", {}, KEPT},
    {"parse_unseen_move_4", "malformed", {}, KEPT},
    {"parse_number_forms", "exponent", {}, KEPT},
    {"parse_hex_and_commas", "given twice", {}, KEPT},
    {"parse_nan_tokens", "malformed", {}, KEPT},
    {"parse_duplicate_word", "given twice", {}, KEPT},
    {"parse_bad_then_good_word", "malformed", {}, KEPT},
    {"parse_missing_value", "a number is missing", {}, KEPT},
    {"parse_control_1c_not_space", "not a G-code command", {}, KEPT},
    {"parse_multibyte_words", "not a G-code command", {}, KEPT},
    {"parse_bom_first_line", "not a G-code command", {}, KEPT},
    {"parse_nul_bytes", "not a G-code command", {}, KEPT},
    {"parse_g92_unparsable_means_all", "unknown parameter", {}, KEPT},
    {"parse_unit_change_g20_ignored", "inches", {}, KEPT},
    {"parse_klipper_other_heater", "no usable temperature", {}, KEPT},
    {"parse_macro_bad_value", "not a usable number", {}, KEPT},
    {"parse_m106_bad_p", "malformed", {}, KEPT},
    {"parse_arc_no_ij", "by its radius", {}, KEPT},
    {"parse_arc_huge", "exponent", {}, KEPT},
    {"parse_huge_coordinates", "exponent", {}, KEPT},
    {"parse_huge_relative_overflow", "exponent", {}, KEPT},
    {"parse_huge_e", "exponent", {}, KEPT},
    {"parse_huge_temps", "exponent", {}, KEPT},
    {"parse_bytes_in_word", "malformed", {}, KEPT},
    {"parse_bytes_as_command", "not a G-code command", {}, KEPT},
    {"parse_bytes_latin1_nbsp", "not a G-code command", {}, KEPT},
    {"parse_bytes_truncated_at_end", "malformed", {}, KEPT},
    {"preview_g92", "names no axis", {}, KEPT},
    {"parse_g92_all", "names no axis", {}, KEPT},
    {"preview_huge", "exponent", {}, KEPT},
    {"preview_relative_overflow", "exponent", {}, KEPT},
    {"preview_bom_later_line", "not a G-code command", {}, KEPT},
    // G92 renames the head's position: the bounds are where the machine goes, 10 mm further than the file's words.
    {"parse_g92_each_axis",
     nullptr,
     {},
     KEPT,
     {"[90.0,90.0,0.2,120.0,100.0,0.4]", "[100.0,100.0,0.2,130.0,110.0,0.4]", "X 90.0 to 120.0 and Y 90.0 to 100.0",
      "X 100.0 to 130.0 and Y 100.0 to 110.0"}},
    // Heating after the print counts.
    {"parse_start_macro_after_print",
     nullptr,
     {},
     KEPT,
     {"\"max_nozzle_c\":210.0,\"max_bed_c\":60.0", "\"max_nozzle_c\":300.0,\"max_bed_c\":100.0",
      "\"nozzle_temp\",\"ok\":true,\"detail\":\"The nozzle prints at 210 °C; PLA takes 190 to 240 °C.\"",
      "\"nozzle_temp\",\"ok\":false,\"detail\":\"Line 19 (a start macro) heats the nozzle to 300 °C, above PLA limit of "
      "240 °C: too hot.\"",
      "\"bed_temp\",\"ok\":true,\"detail\":\"The bed is at 60 °C; PLA takes 25 to 70 °C.\"",
      "\"bed_temp\",\"ok\":false,\"detail\":\"Line 19 (a start macro) heats the bed to 100 °C, above PLA limit of 70 °C: "
      "too hot.\"",
      "\"heaters_off_at_end\",\"ok\":true,\"detail\":\"The nozzle (M104 S0) and the bed (M140 S0) are switched off after "
      "the last layer.\"",
      "\"heaters_off_at_end\",\"ok\":false,\"detail\":\"Line 19 (a start macro) switches a heater on again after the "
      "print ended: the printer stays hot.\""},
     true},
    {"temps_spike_after_last_move_ignored",
     nullptr,
     {},
     KEPT,
     {"\"nozzle_temp\",\"ok\":true,\"detail\":\"The nozzle prints at 210 °C; PLA takes 190 to 240 °C.\"",
      "\"nozzle_temp\",\"ok\":false,\"detail\":\"Line 17 (after the print) heats the nozzle to 300 °C, above PLA limit of "
      "240 °C: too hot.\"",
      "\"bed_temp\",\"ok\":true,\"detail\":\"The bed is at 60 °C; PLA takes 25 to 70 °C.\"",
      "\"bed_temp\",\"ok\":false,\"detail\":\"Line 18 (after the print) heats the bed to 120 °C, above PLA limit of 70 "
      "°C: too hot.\""},
     true},
};

static const Exception *exception_of(Str id) {
    for (size_t i = 0; i < COUNT_OF(EXCEPTIONS); i++) {
        if (str_eq(id, str_from(EXCEPTIONS[i].id))) return &EXCEPTIONS[i];
    }
    return nullptr;
}

// `N0 G28*57` -> `G28`
static Str without_numbers(Arena *a, Str input) {
    Buf b = {};
    for (Str rest = input, line; str_next_line(&rest, &line);) {
        if (str_starts(line, S("N"))) {
            Str number, code, command, sum;
            str_cut(line, S(" "), &number, &code);
            str_cut(code, S("*57"), &command, &sum);
            line = command;
        }
        buf_str(&b, line);
        buf_char(&b, '\n');
    }
    return buf_take(&b, a);
}

static Str respell(Arena *a, const Exception *x, Str input) {
    if (str_eq(str_from(x->id), S("parse_line_numbers_and_checksums"))) return without_numbers(a, input);
    for (size_t i = 0; i + 1 < COUNT_OF(x->pairs) && x->pairs[i]; i += 2)
        input = str_replace(a, input, str_from(x->pairs[i]), str_from(x->pairs[i + 1]));
    return input;
}

// ---- reading the cases ----------------------------------------------------------------------------------------------
static int hex_digit(char c) { return c <= '9' ? c - '0' : (c | 32) - 'a' + 10; }

static void add_piece(Arena *a, Buf *b, const Json *piece, size_t times) {
    Str text = json_str(json_get(piece, "text")), hex = json_str(json_get(piece, "hex"));
    for (size_t n = 0; n < times; n++) {
        if (str_is_some(text)) buf_str(b, text);
        for (size_t i = 0; str_is_some(hex) && i + 1 < hex.len; i += 2)
            buf_char(b, (char)(hex_digit(hex.ptr[i]) * 16 + hex_digit(hex.ptr[i + 1])));
    }
}

static Str input_of(Arena *a, const Json *input) {
    Str file = json_str(json_get(input, "file"));
    if (str_is_some(file)) {
        Str path = str_fmt(a, "gcode/%.*s", STR_ARG(file));
        return utf8_lossy(a, golden_read(a, path.ptr));
    }
    Buf b = {};
    const Json *parts = json_get(input, "parts");
    if (parts) {
        for (size_t i = 0; i < json_len(parts); i++) {
            const Json *part = json_at(parts, i);
            uint64_t times = 0;
            json_u64(json_get(part, "repeat"), &times);
            add_piece(a, &b, part, (size_t)times);
        }
    } else {
        add_piece(a, &b, input, 1);
    }
    return utf8_lossy(a, buf_take(&b, a));
}

// Numbers are f32 in the report: equal when they are the same float. Non-finite ones are null in the golden.
static bool same(const Json *want, const Json *got) {
    double w, g;
    if (json_is(want, J_NULL)) return json_is(got, J_NULL);
    if (json_f64(want, &w)) return json_f64(got, &g) && (float)w == (float)g;
    if (want->type != got->type) return false;
    if (want->type == J_STR) return str_eq(want->s, got->s);
    if (want->type == J_BOOL) return want->b == got->b;
    if (json_len(want) != json_len(got)) return false;
    for (size_t i = 0; i < json_len(want); i++) {
        if (want->type == J_ARR && !same(json_at(want, i), json_at(got, i))) return false;
        if (want->type == J_OBJ && (!str_eq(want->obj.fields[i].key, got->obj.fields[i].key) ||
                                    !same(&want->obj.fields[i].value, &got->obj.fields[i].value)))
            return false;
    }
    return true;
}

static void check_report(Arena *a, const Json *want, const GcodeReport *got) {
    Str text = type_to_text(a, &T_GCODE_REPORT, got);
    Json tree;
    Err err = {};
    REQUIRE(json_parse(a, text, &tree, &err));
    test_checks++;
    if (!same(want, &tree)) {
        Str w = json_text(a, want);
        CHECK_FAILED("report differs:\n   got  %.*s\n   want %.*s", STR_ARG(text), STR_ARG(w));
    }
}

// json_parse reads numbers as serde does, which is off by one bit now and then: read the digits again.
static double exact(Str line, const Json *number) {
    size_t from = number->end;
    while (from > 0 && strchr("0123456789+-.eE", line.ptr[from - 1])) from--;
    double v = 0;
    if (!str_to_f64(str_sub(line, from, number->end), &v)) die("golden number at %zu", from);
    return v;
}

static void check_filament(Arena *a, const Json *want, Str line, Str input) {
    FilamentByLayer f;
    gcode_filament_by_layer(a, input, &f);
    const Json *shares = json_get(want, "shares");
    CHECK_INT(f.shares.len, json_len(shares));
    for (size_t i = 0; i < MIN(f.shares.len, json_len(shares)); i++) {
        bool number = !json_is(json_at(shares, i), J_NULL);
        double w = number ? exact(line, json_at(shares, i)) : 0;
        test_checks++;
        if (number ? f.shares.items[i] != w : isfinite(f.shares.items[i]))
            CHECK_FAILED("share %zu: got %.17g, want %.17g", i, f.shares.items[i], w);
    }
    const Json *through = json_get(want, "through");
    for (size_t i = 0; i < json_len(through); i++) {
        const Json *call = json_at(through, i);
        uint64_t layer = 0, total = 0;
        json_u64(json_at(call, 0), &layer);
        OptU32 t = {};
        if (json_u64(json_at(call, 1), &total)) t = SOME(OptU32, (uint32_t)total);
        OptF32 r = filament_through(&f, (uint32_t)layer, t);
        double w = 0;
        if (json_f64(json_at(call, 2), &w))
            CHECK(r.has && r.v == (float)w);
        else
            CHECK(!r.has || !isfinite(r.v));
    }
}

static const PrinterProfile *profile_of(Arena *a, const Json *profiles, Str name) {
    PrinterProfile *p = NEW(a, PrinterProfile);
    Err err = {};
    if (!type_read(a, &T_PRINTER_PROFILE, json_get_str(profiles, name), p, &err))
        die("profile %.*s: %.*s", STR_ARG(name), STR_ARG(err.msg));
    return p;
}

static Json read_json(Arena *a, const char *path) {
    Json v;
    Err err = {};
    if (!json_parse(a, golden_read(a, path), &v, &err)) die("%s: %.*s", path, STR_ARG(err.msg));
    return v;
}

static Str good_input; // of parse_small_good

static void gcode_case(Arena *a, const Json *c, Str line, const Json *profiles) {
    const Json *want = json_get(c, "report");
    if (!want) return; // only the preview
    Str input = input_of(a, json_get(c, "input"));
    const Exception *x = exception_of(json_str(json_get(c, "id")));
    const PrinterProfile *profile = profile_of(a, profiles, json_str(json_get(c, "profile")));
    Str material = json_str(json_get(c, "material"));
    GcodeReport got, measured;
    gcode_analyze(a, input, profile, material, &got);
    gcode_measure(a, input, material, &measured);
    CHECK_INT(measured.checks.len, 0);
    measured.checks = got.checks;
    CHECK_STR(type_to_text(a, &T_GCODE_REPORT, &measured), type_to_text(a, &T_GCODE_REPORT, &got));

    GcodeReport expected = got;
    bool respelled = x && x->change != KEPT;
    if (respelled) {
        Str normal = respell(a, x, input);
        CHECK(!str_eq(normal, input));
        if (x->change == SAME_AS_GOOD) CHECK_STR(normal, good_input);
        gcode_analyze(a, normal, profile, material, &expected);
        CHECK_STR(type_to_text(a, &T_GCODE_REPORT, &got), type_to_text(a, &T_GCODE_REPORT, &expected));
        FilamentByLayer mine, theirs;
        gcode_filament_by_layer(a, input, &mine);
        gcode_filament_by_layer(a, normal, &theirs);
        REQUIRE(mine.shares.len == theirs.shares.len);
        for (size_t i = 0; i < mine.shares.len; i++) CHECK(mine.shares.items[i] == theirs.shares.items[i]);
        if (x->change == OFF_BED) {
            CHECK(!report_passed(&got));
            list_for(const GcodeCheck, k, &got.checks) {
                if (str_eq(k->name, S("fits_bed"))) CHECK(!k->ok && str_has(k->detail, S("999.0")));
            }
        }
    }
    if (x && x->why) {
        // One check more than the rest, and it fails.
        REQUIRE(expected.checks.len > 0);
        GcodeCheck last = expected.checks.items[--expected.checks.len];
        CHECK_STR(last.name, S(CHECK_NAME));
        CHECK(!last.ok);
        CHECK(str_has(last.detail, str_from(x->why)));
        CHECK(!report_passed(&got));
    } else {
        list_for(const GcodeCheck, k, &got.checks) CHECK(!str_eq(k->name, S(CHECK_NAME)));
    }
    if (respelled) return;
    Json changed;
    if (x && x->now[0]) {
        Str w = json_text(a, want);
        for (size_t i = 0; i + 1 < COUNT_OF(x->now) && x->now[i]; i += 2) {
            CHECK(str_has(w, str_from(x->now[i])));
            w = str_replace(a, w, str_from(x->now[i]), str_from(x->now[i + 1]));
        }
        Err err = {};
        REQUIRE(json_parse(a, w, &changed, &err));
        want = &changed;
    }
    check_report(a, want, &expected);
    if (x && x->fails_now)
        CHECK(!report_passed(&expected) && json_bool(json_get(c, "passed"), false));
    else
        CHECK(report_passed(&expected) == json_bool(json_get(c, "passed"), false));
    const Json *filament = json_get(c, "filament");
    if (filament) check_filament(a, filament, line, input);
}

TEST(cases) {
    Arena *top = arena_new();
    Json profiles = read_json(top, "gcode/profiles.json");
    Str rest = golden_read(top, "gcode/cases.jsonl");
    Arena *a = arena_new();
    Str line;
    size_t reports = 0, lookups = 0, excepted = 0;
    while (str_next_line(&rest, &line)) {
        Json c;
        Err err = {};
        REQUIRE(json_parse(a, line, &c, &err));
        Str kind = json_str(json_get(&c, "kind"));
        Str id = str_dup(top, json_str(json_get(&c, "id")));
        test_context = id.ptr;
        if (str_eq(kind, S("gcode"))) {
            reports += json_get(&c, "report") != nullptr;
            excepted += exception_of(id) != nullptr;
            if (str_eq(id, S("parse_small_good"))) good_input = input_of(top, json_get(&c, "input"));
            int before = test_failures;
            gcode_case(a, &c, line, &profiles);
            if (test_failures > before) printf("     differs: %s\n", id.ptr);
        } else if (str_eq(kind, S("lookup"))) {
            lookups++;
            const Material *m = material_lookup(json_str(json_get(&c, "name")));
            const Json *want = json_get(&c, "material");
            if (json_is(want, J_NULL))
                CHECK(!m);
            else
                CHECK_STR(m ? str_from(m->name) : STR_NONE, json_str(want));
        } else if (str_eq(kind, S("old_report"))) {
            GcodeReport r = {.material = S("")};
            REQUIRE(type_parse(a, &T_GCODE_REPORT, json_str(json_get(&c, "stored")), &r, &err));
            check_report(a, json_get(&c, "report"), &r);
        }
        arena_reset(a);
    }
    test_context = "cases";
    printf("     %zu reports, %zu lookups, %zu documented exceptions\n", reports, lookups, excepted);
    CHECK(reports > 400 && lookups == 50);
    CHECK_INT(excepted, COUNT_OF(EXCEPTIONS)); // every exception is a case
    arena_free(a);
    arena_free(top);
}

TEST(material_table) {
    Arena *a = arena_new();
    Json table = read_json(a, "gcode/materials.json");
    double v = 0;
    CHECK(json_f64(json_get(&table, "filament_diameter_mm"), &v) && v == FILAMENT_DIAMETER_MM);
    CHECK(json_f64(json_get(&table, "default_density"), &v) && v == DEFAULT_DENSITY);
    const Json *list = json_get(&table, "materials");
    REQUIRE(json_len(list) == MATERIAL_COUNT);
    for (size_t i = 0; i < MATERIAL_COUNT; i++) {
        const Json *m = json_at(list, i);
        const Material *mine = &MATERIALS[i];
        CHECK_STR(str_from(mine->name), json_str(json_get(m, "name")));
        for (int k = 0; k < 2; k++) {
            CHECK(json_f64(json_at(json_get(m, "nozzle_c"), (size_t)k), &v) && v == mine->nozzle_c[k]);
            CHECK(json_f64(json_at(json_get(m, "bed_c"), (size_t)k), &v) && v == mine->bed_c[k]);
        }
        CHECK(json_f64(json_get(m, "density"), &v) && v == mine->density);
        CHECK(json_bool(json_get(m, "needs_fan"), !mine->cooling.needs_fan) == mine->cooling.needs_fan);
        CHECK(json_f64(json_get(m, "from_layer"), &v) && v == (double)mine->cooling.from_layer);
        CHECK(json_f64(json_get(m, "max_fan"), &v) && v == mine->cooling.max_fan);
    }
    arena_free(a);
}

TEST_MAIN
