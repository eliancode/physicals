// STEP and BREP files, and the numbers of the recorded shapes against those the Python worker gave on OpenCASCADE 8.
#include "cad/occ.h"
#include "test.h"
#include <math.h>
#include <unistd.h>

#define NEAR(got, want, tol)                                                                                           \
    do {                                                                                                               \
        double g_ = (got), w_ = (want);                                                                                \
        test_checks++;                                                                                                 \
        if (!(fabs(g_ - w_) <= (tol))) CHECK_FAILED("%s: got %.12g, want %.12g", #got, g_, w_);                        \
    } while (0)

static int count(Occ s, OccKind kind) {
    Occ *out;
    return occ_subs(s, kind, &out);
}

static bool exists(Str path) { return access(path.ptr, R_OK) == 0; }

static double number(const Json *value) {
    double x = NAN;
    return json_f64(value, &x) ? x : NAN;
}

static void compare(Occ shape, const Json *answer, const char *what) {
    static char context[300];
    snprintf(context, sizeof context, "%s %s", what, test_context);
    // An assembly's report adds up its printed parts, which is not the volume of the whole.
    const bool parts = json_get(answer, "parts") != nullptr;
    const Json *volume = parts ? nullptr : json_get(answer, "volume_mm3"), *area = json_get(answer, "area_mm2");
    if (volume) {
        double want = number(volume);
        NEAR(occ_volume(shape), want, MAX(0.011, 1e-5 * fabs(want)));
    }
    if (area) {
        double want = number(area);
        NEAR(occ_area(shape), want, MAX(0.11, 1e-5 * want));
    }
    if (json_get(answer, "solids") && !json_get(answer, "parts")) {
        double want = number(json_get(answer, "solids"));
        if (!isnan(want)) CHECK_INT(count(shape, OCC_SOLID), want);
    }
    const Json *valid = json_get(answer, "valid");
    if (valid) CHECK(occ_valid(shape) == json_bool(valid, false));
    const Json *box = json_get(answer, "bbox");
    if (box) {
        Bounds b;
        CHECK(occ_bounds(shape, &b));
        const Json *min = json_get(box, "min"), *max = json_get(box, "max");
        const double low[3] = {b.min.x, b.min.y, b.min.z}, high[3] = {b.max.x, b.max.y, b.max.z};
        for (int i = 0; i < 3 && min && max; i++) {
            NEAR(low[i], number(json_at(min, i)), 0.011);
            NEAR(high[i], number(json_at(max, i)), 0.011);
        }
    }
}

// The answer of one recorded run; null when there is none.
static const Json *recorded(Arena *a, Str folder, const char *run) {
    Str path = str_fmt(a, "%.*s/%s.json", STR_ARG(folder), run), text;
    if (!exists(path)) return nullptr;
    Json *file = NEW(a, Json);
    Err err = {};
    CHECK(file_read(a, path, SIZE_MAX, &text, &err));
    CHECK(json_parse(a, text, file, &err));
    return json_get(file, "answer");
}

static Str temp_path(Arena *a, const char *end) {
    return path_join(a, temp_root(a), str_fmt(a, "occ_files_test.%d%s", (int)getpid(), end));
}

TEST(goldens) {
    Arena *a = arena_new();
    Str cases = golden(a, "cad/cases");
    StrList names = {};
    REQUIRE(list_dir(a, cases, &names, nullptr) && names.len);
    Str tmp = temp_path(a, "");
    Str step_again = str_fmt(a, "%.*s.step", STR_ARG(tmp)), brep_again = str_fmt(a, "%.*s.brep", STR_ARG(tmp));
    int shapes = 0;
    for (size_t i = 0; i < names.len; i++) {
        const char *name = str_c(a, names.items[i]);
        if (name[0] == '.') continue;
        static char context[300];
        snprintf(context, sizeof context, "%s", name);
        test_context = context;
        Str folder = str_fmt(a, "%.*s/%s", STR_ARG(cases), name);
        Str brep = str_fmt(a, "%.*s/model/shape.brep", STR_ARG(folder));
        Str step = str_fmt(a, "%.*s/model/part.step", STR_ARG(folder));
        if (!exists(brep)) continue;
        shapes++;
        Occ shape = occ_read_brep(brep.ptr);
        CHECK(shape);
        if (!shape) continue;

        const Json *built = recorded(a, folder, "build"), *inspected = recorded(a, folder, "inspect0");
        if (built && json_bool(json_get(built, "ok"), false)) compare(shape, built, "brep");
        const double volume = occ_volume(shape), area = occ_area(shape);
        const int solids = count(shape, OCC_SOLID), faces = count(shape, OCC_FACE);

        // The recorded STEP file, against what the worker's `inspect` said of it.
        snprintf(context, sizeof context, "%s", name);
        test_context = context;
        // Reading STEP turns a solid that is inside out the right way, here as in the worker.
        bool sound = volume > 0.001 && occ_valid(shape);
        Occ *each;
        const int bodies = occ_subs(shape, OCC_SOLID, &each);
        for (int k = 0; k < bodies; k++) sound = sound && occ_volume(each[k]) > 0;
        if (exists(step)) {
            Occ read = occ_read_step(step.ptr);
            CHECK(read);
            if (read && inspected && json_bool(json_get(inspected, "ok"), false)) compare(read, inspected, "step");
            if (read && sound) {
                NEAR(occ_volume(read), volume, MAX(0.011, 1e-5 * volume));
                CHECK_INT(count(read, OCC_SOLID), solids);
                CHECK_INT(count(read, OCC_FACE), faces);
            }
        }
        // And what we write reads back the same.
        snprintf(context, sizeof context, "%s", name);
        test_context = context;
        OccTree root = {.shape = shape, .name = "part"};
        CHECK(occ_write_step(&root, step_again.ptr));
        Occ back = occ_read_step(step_again.ptr);
        CHECK(back);
        if (back && sound) {
            NEAR(occ_volume(back), volume, MAX(0.011, 1e-5 * volume));
            NEAR(occ_area(back), area, MAX(0.11, 1e-5 * area));
            CHECK_INT(count(back, OCC_SOLID), solids);
            CHECK_INT(count(back, OCC_FACE), faces);
        }
        CHECK(occ_write_brep(shape, brep_again.ptr));
        Occ copy = occ_read_brep(brep_again.ptr);
        CHECK(copy);
        if (copy) NEAR(occ_volume(copy), volume, 1e-9 * fabs(volume) + 1e-9);
    }
    unlink(step_again.ptr);
    unlink(brep_again.ptr);
    test_context = "goldens";
    CHECK(shapes > 60);
    arena_free(a);
}

static Str slurp(Arena *a, Str path) {
    Str text = STR_NONE;
    Err err = {};
    CHECK(file_read(a, path, SIZE_MAX, &text, &err));
    return text;
}

static int occurrences(Str text, const char *needle) {
    int found = 0;
    ptrdiff_t at;
    while ((at = str_find(text, str_from(needle))) >= 0) {
        found++;
        text = str_from_pos(text, at + strlen(needle));
    }
    return found;
}

static Mat shift(double x, double y, double z) { return (Mat){{{1, 0, 0, x}, {0, 1, 0, y}, {0, 0, 1, z}}}; }

TEST(assembly_names_colors_places) {
    Arena *a = arena_new();
    Str path = temp_path(a, ".asm.step");
    Occ box = occ_box((V){0, 0, 0}, (V){10, 10, 2});
    Occ pin = occ_cylinder(2, 8);
    REQUIRE(box && pin);
    OccTree pins[2] = {
        {.shape = occ_moved(pin, shift(3, 3, 2)), .name = "pin", .color = "#ff8000"},
        {.shape = occ_moved(pin, shift(7, 7, 2)), .name = "pin", .color = "#ff8000"},
    };
    OccTree unnamed[1] = {{.shape = occ_box((V){40, 0, 0}, (V){10, 10, 2})}};
    OccTree parts[4] = {
        {.shape = box, .name = "base", .color = "#5b8def"},
        pins[0],
        pins[1],
        {.place = shift(0, 0, 100), .name = "lid", .children = unnamed, .count = 1},
    };
    OccTree root = {.place = shift(0, 20, 0), .name = "hinged box", .children = parts, .count = 4};
    CHECK(occ_write_step(&root, path.ptr));
    Str text = slurp(a, path);
    CHECK(str_has(text, S("PRODUCT('hinged box'")));
    CHECK(str_has(text, S("PRODUCT('base'")));
    CHECK(str_has(text, S("PRODUCT('pin'")));
    CHECK(str_has(text, S("PRODUCT('lid-0'")));
    CHECK(str_has(text, S("PRODUCT('lid-1'")));
    CHECK(str_has(text, S("physical-cad")));
    // None more for each place a part stands in.
    CHECK_INT(occurrences(text, "PRESENTATION_STYLE_BY_CONTEXT"), 0);
    CHECK(str_has(text, S("COLOUR_RGB")));
    CHECK_INT(occurrences(text, "PRODUCT('pin'"), 1); // one part, twice in the assembly
    CHECK(str_has(text, S("SI_UNIT(.MILLI.,.METRE.)")));

    Occ back = occ_read_step(path.ptr);
    REQUIRE(back);
    CHECK_INT(count(back, OCC_SOLID), 4);
    NEAR(occ_volume(back), 200 + 200 + 2 * M_PI * 4 * 8, 1e-3);
    Bounds b;
    CHECK(occ_bounds(back, &b));
    NEAR(b.min.x, 0, 1e-3);
    NEAR(b.max.x, 50, 1e-3);
    NEAR(b.min.y, 20, 1e-3);
    NEAR(b.max.y, 30, 1e-3);
    NEAR(b.max.z, 102, 1e-3);
    Occ *children;
    // The root has a place, so it is written as one instance of the assembly, as build123d does.
    CHECK_INT(occ_children(back, &children), 1);
    CHECK_INT(occ_children(children[0], &children), 4);

    // One part with a place comes back as itself, not wrapped.
    OccTree one = {.shape = occ_moved(box, shift(5, 0, 0)), .name = "solo", .color = "#000000"};
    CHECK(occ_write_step(&one, path.ptr));
    back = occ_read_step(path.ptr);
    REQUIRE(back);
    CHECK_INT(occ_kind(back), OCC_SOLID);
    CHECK(occ_bounds(back, &b));
    NEAR(b.min.x, 5, 1e-6);

    // A group placed where it already is, as the program passes one, is written once, not as an instance of itself.
    OccTree still = {
        .place = {{{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}}}, .name = "thing", .children = parts, .count = 2};
    CHECK(occ_write_step(&still, path.ptr));
    CHECK_INT(occurrences(slurp(a, path), "PRODUCT('thing'"), 1);

    // A flat shape and a line can be written too.
    OccTree flat = {.shape =
                        occ_face(occ_ellipse_arc((V){0, 0, 0}, (V){0, 0, 1}, (V){1, 0, 0}, 3, 3, 0, 360), nullptr, 0),
                    .color = "#00ff00"};
    CHECK(occ_write_step(&flat, path.ptr));
    CHECK(occ_read_step(path.ptr));
    unlink(path.ptr);
    arena_free(a);
}

TEST(errors) {
    Arena *a = arena_new();
    Occ box = occ_box((V){0, 0, 0}, (V){1, 1, 1});
    CHECK(!occ_read_step("/nonexistent/part.step"));
    CHECK(strstr(occ_error(), "there is no file /nonexistent/part.step"));
    CHECK(!occ_read_brep("/nonexistent/x.brep"));
    CHECK(!occ_read_step(str_c(a, temp_root(a))));
    OccTree root = {.shape = box, .name = "x"};
    CHECK(!occ_write_step(&root, "/nonexistent/x.step"));
    CHECK(strstr(occ_error(), "STEP"));
    CHECK(!occ_write_brep(box, "/nonexistent/x.brep"));
    OccTree empty = {.shape = occ_join(nullptr, 0)};
    CHECK(!occ_write_step(&empty, str_c(a, temp_path(a, ".never"))));
    CHECK(strstr(occ_error(), "empty"));
    OccTree color = {.shape = box, .color = "red"};
    CHECK(!occ_write_step(&color, str_c(a, temp_path(a, ".never"))));
    CHECK(strstr(occ_error(), "colour"));
    arena_free(a);
}

// A STEP or BREP file is outside input: cut and scrambled copies must be refused or read, never crash.
TEST(broken_files) {
    Arena *a = arena_new();
    const char *kinds[] = {"step", "brep"};
    Occ box = occ_cut(occ_box((V){0, 0, 0}, (V){10, 10, 10}), (Occ[]){occ_cylinder(2, 20)}, 1);
    for (int k = 0; k < 2; k++) {
        Str path = temp_path(a, str_c(a, str_fmt(a, ".broken.%s", kinds[k])));
        OccTree root = {.shape = box, .name = "x"};
        CHECK(k == 0 ? occ_write_step(&root, path.ptr) : occ_write_brep(box, path.ptr));
        Str text = slurp(a, path);
        for (int i = 0; i <= 8; i++) {
            FILE *f = fopen(path.ptr, "wb");
            REQUIRE(f);
            fwrite(text.ptr, 1, text.len * (size_t)i / 9, f);
            fclose(f);
            Occ read = k == 0 ? occ_read_step(path.ptr) : occ_read_brep(path.ptr);
            if (read) (void)occ_volume(read);
        }
        FILE *f = fopen(path.ptr, "wb");
        REQUIRE(f);
        fputs("this is not a shape\n", f);
        fclose(f);
        CHECK(!(k == 0 ? occ_read_step(path.ptr) : occ_read_brep(path.ptr)));
        unlink(path.ptr);
    }
    arena_free(a);
}

TEST_MAIN
