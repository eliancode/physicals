// The STL and numbers of each part and the plate, against what the recorded builds wrote.
#include "cad/_scene.h"

TEST(rows_on_the_bed) {
    Arena *a = lib_arena();
    double sizes[][2] = {{30, 6}, {10, 10}, {40, 4}};
    double corners[3][2];
    REQUIRE(plate_lay_out(a, sizes, 3, corners));
    CHECK(corners[1][0] == 0 && corners[1][1] == 0); // the deepest first
    CHECK(corners[0][0] == 16 && corners[0][1] == 0);
    CHECK(corners[2][0] == 52 && corners[2][1] == 0);
    double wide[][2] = {{150, 20}, {150, 30}, {90, 30}};
    REQUIRE(plate_lay_out(a, wide, 3, corners));
    CHECK(corners[1][0] == 0 && corners[1][1] == 0);
    CHECK(corners[2][0] == 0 && corners[2][1] == 36); // 150 + 6 + 90 is over 244
    CHECK(corners[0][0] == 0 && corners[0][1] == 72); // and so is 90 + 6 + 150
    double slabs[][2] = {{150, 150}, {150, 150}};
    CHECK(!plate_lay_out(a, slabs, 2, corners));
    double huge[][2] = {{245, 1}};
    CHECK(!plate_lay_out(a, huge, 1, corners));
    double full[][2] = {{244, 244}};
    CHECK(plate_lay_out(a, full, 1, corners));
    CHECK(plate_lay_out(a, full, 0, corners));
}

typedef struct Stats {
    size_t triangles;
    V min, max;
    double volume;
} Stats;

static Stats stl_stats(Arena *a, Str path) {
    Str data = read_text(a, path);
    Stats s = {.min = {INFINITY, INFINITY, INFINITY}, .max = {-INFINITY, -INFINITY, -INFINITY}};
    uint32_t count = 0;
    if (data.len >= 84) memcpy(&count, data.ptr + 80, 4);
    if (data.len != 84 + (size_t)count * 50) return (Stats){};
    s.triangles = count;
    for (size_t t = 0; t < count; t++) {
        float f[9];
        memcpy(f, data.ptr + 84 + t * 50 + 12, sizeof f);
        V p[3];
        for (int i = 0; i < 3; i++) {
            p[i] = (V){f[3 * i], f[3 * i + 1], f[3 * i + 2]};
            s.min = (V){fmin(s.min.x, p[i].x), fmin(s.min.y, p[i].y), fmin(s.min.z, p[i].z)};
            s.max = (V){fmax(s.max.x, p[i].x), fmax(s.max.y, p[i].y), fmax(s.max.z, p[i].z)};
        }
        s.volume += v_dot(p[0], v_cross(p[1], p[2])) / 6;
    }
    return s;
}

static Json without(Arena *a, const Json *object, const char *const *keys) {
    Json out = json_obj();
    for (size_t i = 0; i < json_len(object); i++) {
        bool skip = false;
        for (const char *const *key = keys; *key; key++) skip |= str_eq(object->obj.fields[i].key, str_from(*key));
        if (!skip) json_set_str(a, &out, object->obj.fields[i].key, object->obj.fields[i].value);
    }
    return out;
}

// The keys in the same order, and the files as bare names.
static void same_keys(const Json *want, const Json *got) {
    CHECK_INT(json_len(got), json_len(want));
    for (size_t i = 0; i < json_len(want) && i < json_len(got); i++)
        CHECK_STR(got->obj.fields[i].key, want->obj.fields[i].key);
}

static void check_case(Arena *a, const char *name) {
    Scene scene = scene_load(a, name);
    Json recorded = case_answer(a, name, "build.json");
    Str staging = temp_dir(a, "plate");
    Json report;
    Err err = {};
    Str made = str_fmt(a, "%.*s", STR_ARG(json_str(json_get(&recorded, "name"))));
    Str step = json_str(json_get(&recorded, "step"));
    if (!assembly_export(a, &scene.of, &scene.source, &scene.plans, made, step, staging, &report, &err)) {
        CHECK_FAILED("%.*s", STR_ARG(err.msg));
        return;
    }
    const char *summed[] = {"ok", "name", "step", "bbox", "volume_mm3", "solid_mass_pla_g"};
    for (size_t i = 0; i < COUNT_OF(summed); i++)
        CHECK_NEAR(json_get(&recorded, summed[i]), json_get(&report, summed[i]));
    CHECK_NEAR(json_get(&recorded, "parts"), json_get(&report, "parts"));
    const Json *parts = json_get(&recorded, "parts"), *ours = json_get(&report, "parts");
    for (size_t i = 0; i < json_len(parts) && i < json_len(ours); i++) same_keys(json_at(parts, i), json_at(ours, i));
    const Json *plate = json_get(&recorded, "plate"), *our_plate = json_get(&report, "plate");
    CHECK(!plate == !our_plate);
    if (plate && our_plate) {
        CHECK_NEAR(plate, our_plate);
        same_keys(plate, our_plate);
    }
    // Every warning of a part is in the recorded answer, where the design's other warnings follow them.
    const Json *warnings = json_get(&report, "warnings"), *all = json_get(&recorded, "warnings");
    Json first = json_arr();
    for (size_t i = 0; i < json_len(all); i++) {
        Str text = json_str(json_at(all, i));
        if (str_starts(text, S("in no step")) || str_starts(text, S("left from"))) continue;
        ptrdiff_t at = str_find(text, S("`print_as = {'"));
        if (at >= 0) {
            Str part = str_from_pos(text, (size_t)at + 14);
            part = str_sub(part, 0, (size_t)str_find_char(part, '\''));
            text = str_fmt(a, "%.*s`print_as(\"%.*s\", 0, 90, 0);`", (int)at, text.ptr, STR_ARG(part));
        }
        json_push(a, &first, json_from_str(text));
    }
    CHECK_NEAR(&first, warnings);

    Json stl = parse_text(a, read_text(a, case_file(a, name, "model/stl.json")));
    for (size_t i = 0; i < json_len(&stl); i++) {
        Str file = stl.obj.fields[i].key;
        const Json *want = &stl.obj.fields[i].value;
        Str path = path_join(a, staging, file);
        if (!file_exists(path)) {
            CHECK_FAILED("no %.*s", STR_ARG(file));
            continue;
        }
        Stats s = stl_stats(a, path);
        double triangles = number_in(json_get(want, "triangles")), volume = number_in(json_get(want, "volume_mm3"));
        if (fabs((double)s.triangles - triangles) > fmax(4, 0.05 * triangles))
            CHECK_FAILED("%.*s: %zu triangles, want %g", STR_ARG(file), s.triangles, triangles);
        if (fabs(s.volume - volume) > fmax(0.5, 0.003 * fabs(volume)))
            CHECK_FAILED("%.*s: %g mm3, want %g", STR_ARG(file), s.volume, volume);
        const double lo[3] = {s.min.x, s.min.y, s.min.z}, hi[3] = {s.max.x, s.max.y, s.max.z};
        for (int k = 0; k < 3; k++) {
            CHECK(fabs(lo[k] - number_in(json_at(json_get(want, "min"), (size_t)k))) <= 0.011);
            CHECK(fabs(hi[k] - number_in(json_at(json_get(want, "max"), (size_t)k))) <= 0.011);
        }
    }
    remove_tree(a, staging, &err);
}

TEST(recorded_builds) {
    Arena *a = lib_arena();
    StrList names = case_names(a);
    int cases = 0;
    list_for(Str, name, &names) {
        if (!case_has(a, name->ptr, "model/scene.json") || !case_has(a, name->ptr, "build.json")) continue;
        test_context = name->ptr;
        int64_t from = mono_ms();
        check_case(a, name->ptr);
        fprintf(stderr, "  %.*s: %lld ms\n", STR_ARG(*name), (long long)(mono_ms() - from));
        cases++;
    }
    CHECK(cases >= 12);
}

static bool refused(Arena *a, const char *first, const char *second, Str *why) {
    Assembly of = {.several = true};
    Occ cube = occ_box((V){0, 0, 0}, (V){5, 5, 5});
    const char *names[] = {first, second};
    for (int i = 0; i < 2; i++) {
        list_push(a, &of.kinds, (CadKind){str_from(names[i]), cube, STR_NONE, 1});
        Shape node = cad_put((CadNode){.kind = CAD_PLAIN, .occ = cube, .at = {"/x/part.c", 7 + i}});
        list_push(a, &of.instances, (CadInstance){.node = node, .kind = i, .place = mat_identity()});
    }
    of.whole = cube;
    CadPlans plans = {};
    CheckedPlans checked = {.buy = json_arr()};
    Json report;
    Err err = {};
    Str staging = temp_dir(a, "plate");
    bool good = assembly_export(a, &of, &plans, &checked, S("part"), S("/x/part.step"), staging, &report, &err);
    *why = err.msg;
    remove_tree(a, staging, &err);
    return !good;
}

TEST(labels_that_make_no_file_name) {
    Arena *a = lib_arena();
    Str why;
    CHECK(refused(a, "arm", "Arm!", &why));
    CHECK_STR(why, S("part.c:8: the labels 'Arm!' and 'arm' make the same file name; rename one"));
    CHECK(refused(a, "+++", "post", &why));
    CHECK_STR(why, S("part.c:7: the labels '+++' and '' make the same file name; rename one"));
}

TEST_MAIN
