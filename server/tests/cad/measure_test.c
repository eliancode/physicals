// The STL, the numbers of a build and the thin walls.
#include "cad/_cases.h"
#include <math.h>
#include <unistd.h>

static Str folder; // for the STL files

static uint32_t stl_count(Str data) {
    uint32_t count = 0;
    if (data.len >= 84) memcpy(&count, data.ptr + 80, sizeof count);
    return data.len == 84 + 50 * (size_t)count ? count : UINT32_MAX;
}

// The cases whose build made one part, whose shape and answer are recorded. The BREP is the built shape itself; a STEP
// would not keep a solid that is inside out.
typedef struct Built {
    Str name;
    Occ shape;
    Json answer, stl; // the build's answer, and the recorded statistics of its STL
} Built;

static bool built_of(Arena *a, Str name, Built *out) {
    Str dir = path_join(a, cases_root(a), name), shape = path_join(a, dir, S("model/shape.brep"));
    Str answer = path_join(a, dir, S("build.json")), stats = path_join(a, dir, S("model/stl.json"));
    if (!file_exists(shape) || !file_exists(answer) || !file_exists(stats)) return false;
    Json recorded = cases_json(a, answer, name), stl = cases_json(a, stats, name);
    const Json *said = json_get(&recorded, "answer");
    // A design of several parts has no numbers of its own, and a STEP cannot say what a script said.
    if (!json_bool(json_get(said, "ok"), false) || json_get(said, "parts") || !json_get(&stl, "part.stl")) return false;
    *out = (Built){.name = name, .answer = *said, .stl = *json_get(&stl, "part.stl")};
    out->shape = occ_read_brep(str_c(a, shape));
    return out->shape != nullptr;
}

static double number(const Json *v, const char *path) {
    double out = NAN;
    json_f64(json_path(v, path), &out);
    return out;
}

// Warnings that come from the script and not from the shape.
static bool of_the_shape(Str warning) {
    static const char *const starts[] = {"shape is not valid", "STL mesh",       "a solid is inside out",
                                         "the STL holds",      "a bounding box", "walls a "};
    for (size_t i = 0; i < COUNT_OF(starts); i++)
        if (str_starts(warning, str_from(starts[i]))) return true;
    return str_has(warning, S(" solids: the part is"));
}

static size_t shard_from, shard_step = 1;

TEST(builds) {
    Arena *a = arena_new();
    StrList names = {};
    Err err = {};
    REQUIRE(list_dir(a, cases_root(a), &names, &err));
    size_t seen = 0;
    for (size_t i = shard_from; i < names.len; i += shard_step) {
        Arena *one = arena_new();
        Built built;
        if (!built_of(one, names.items[i], &built)) {
            arena_free(one);
            continue;
        }
        test_context = str_c(a, names.items[i]);
        seen++;
        Str stl = path_join(one, folder, str_fmt(one, "%.*s.stl", STR_ARG(names.items[i])));
        Json report;
        if (!stl_write(built.shape, stl, &err) ||
            !measure_json(one, built.shape, stl, S("part"), S("part.step"), &report, &err) ||
            !describe_json(one, built.shape, &report, &err)) {
            CHECK_FAILED("%.*s", STR_ARG(err.msg));
            arena_free(one);
            continue;
        }
        static const char *const keys[] = {"bbox",  "volume_mm3", "area_mm2",       "solids",
                                           "valid", "watertight", "triangles",      "solid_mass_pla_g",
                                           "holes", "cylinders",  "rounded_corners"};
        Json want = json_obj(), got = json_obj();
        for (size_t k = 0; k < COUNT_OF(keys); k++) {
            if (json_get(&built.answer, keys[k])) json_set(one, &want, keys[k], *json_get(&built.answer, keys[k]));
            if (json_get(&report, keys[k])) json_set(one, &got, keys[k], *json_get(&report, keys[k]));
        }
        Json want_warnings = json_arr(), got_warnings = json_arr();
        const Json *said = json_get(&built.answer, "warnings"), *say = json_get(&report, "warnings");
        for (size_t k = 0; k < json_len(said); k++)
            if (of_the_shape(json_str(json_at(said, k)))) json_push(one, &want_warnings, *json_at(said, k));
        for (size_t k = 0; k < json_len(say); k++) json_push(one, &got_warnings, *json_at(say, k));
        json_set(one, &want, "warnings", want_warnings);
        json_set(one, &got, "warnings", got_warnings);
        // The one text that is said our way.
        for (size_t k = 0; k < json_len(&want_warnings); k++)
            if (str_starts(want_warnings.arr.items[k].s, S("shape is not valid")))
                want_warnings.arr.items[k] =
                    json_lit("shape is not valid; check for self-intersections or bad booleans");
        Buf why = {};
        test_checks++;
        if (!json_near(&want, &got, &why)) CHECK_FAILED("\n%.*s", (int)MIN(why.len, 3000), why.ptr);
        buf_free(&why);

        // The STL has the recorded triangles, as far as the kernel's version allows.
        Str data;
        REQUIRE(file_read(one, stl, SIZE_MAX, &data, &err));
        double triangles = number(&built.stl, "triangles"), ours = stl_count(data);
        CHECK(fabs(triangles - ours) <= fmax(5, 0.05 * triangles));
        unlink(str_c(one, stl));
        arena_free(one);
    }
    printf("%zu builds compared\n", seen);
    CHECK(seen >= 5);
    arena_free(a);
}

static Json measured(Arena *a, Occ s, Err *err) {
    Str stl = path_join(a, folder, S("measured.stl"));
    Json out = json_null();
    if (stl_write(s, stl, err)) measure_json(a, s, stl, S("part"), S("part.step"), &out, err);
    return out;
}

static Str warnings_of(Arena *a, const Json *report) {
    const Json *list = json_get(report, "warnings");
    return list ? json_text(a, list) : S("none");
}

TEST(a_box) {
    Arena *a = arena_new();
    Err err = {};
    Occ box = occ_box((V){-2.5, -2.5, -2.5}, (V){5, 5, 5});
    Json got = measured(a, box, &err);
    Json want = json_const(
        a, "{\"ok\":true,\"name\":\"part\",\"step\":\"part.step\",\"stl\":\"\",\"bbox\":{\"min\":[-2.5,-2.5,-2.5],"
           "\"max\":[2.5,2.5,2.5],\"size\":[5,5,5]},\"volume_mm3\":125,\"area_mm2\":150,\"solids\":1,\"valid\":true,"
           "\"watertight\":true,\"triangles\":12,\"solid_mass_pla_g\":0.155,\"warnings\":[]}");
    json_set(a, &want, "stl", json_from_str(path_join(a, folder, S("measured.stl"))));
    Buf why = {};
    if (!json_near(&want, &got, &why)) CHECK_FAILED("\n%.*s", (int)why.len, why.ptr);
    buf_free(&why);
    arena_free(a);
}

TEST(warnings) {
    Arena *a = arena_new();
    Err err = {};
    Occ two[2] = {occ_box((V){0, 0, 0}, (V){300, 5, 5}), occ_box((V){0, 10, 0}, (V){5, 5, 0.2})};
    Json got = measured(a, occ_compound(two, 2), &err);
    CHECK_STR(warnings_of(a, &got), S("[\"2 solids: the part is several disconnected bodies\","
                                      "\"a bounding box dimension exceeds the 256 mm print bed (max 300.00 mm)\"]"));
    got = measured(a, two[1], &err);
    CHECK_STR(warnings_of(a, &got), S("[\"a bounding box dimension is under 0.4 mm (min 0.200 mm)\"]"));
    // A face on its own is an open mesh.
    Occ *faces = nullptr;
    REQUIRE(occ_subs(two[0], OCC_FACE, &faces) == 6);
    got = measured(a, occ_compound(faces, 5), &err);
    CHECK(!json_bool(json_get(&got, "watertight"), true));
    CHECK(str_has(warnings_of(a, &got), S("STL mesh is not watertight")));
    arena_free(a);
}

TEST(stl_refusals) {
    Arena *a = arena_new();
    Err err = {};
    Occ box = occ_box((V){0, 0, 0}, (V){1, 1, 1});
    CHECK(!stl_write(box, S("/nowhere/x.stl"), &err));
    Json got;
    CHECK(!measure_json(a, box, S("/nowhere/x.stl"), S("x"), S("x.step"), &got, &err));
    // Whatever is not a binary STL holds no triangles: cut short, padded, or with a count that lies.
    Str stl = path_join(a, folder, S("broken.stl")), data;
    REQUIRE(stl_write(box, stl, &err));
    REQUIRE(file_read(a, stl, SIZE_MAX, &data, &err));
    for (size_t len = 0; len <= data.len + 1; len += 37) {
        Str cut = len <= data.len ? str_sub(data, 0, len) : data;
        REQUIRE(file_write(a, stl, cut, 0600, &err));
        REQUIRE(measure_json(a, box, stl, S("x"), S("x.step"), &got, &err));
        CHECK_INT(number(&got, "triangles"), len == data.len ? 12 : 0);
    }
    char *lie = str_c(a, data);
    memset(lie + 80, 0xff, 4);
    REQUIRE(file_write(a, stl, (Str){lie, data.len}, 0600, &err));
    REQUIRE(measure_json(a, box, stl, S("x"), S("x.step"), &got, &err));
    CHECK_INT(number(&got, "triangles"), 0);
    arena_free(a);
}

TEST(thin) {
    Arena *a = arena_new();
    Err err = {};
    // A box with a slot that leaves 0.5 mm on one side, and a lid of 0.5 mm, which is enough lying down.
    Occ body = occ_box((V){0, 0, 0}, (V){20, 10, 10});
    Occ slot = occ_box((V){0.5, -1, 0.5}, (V){15, 12, 20});
    Occ part = occ_cut(body, &slot, 1);
    WallList walls;
    REQUIRE(thin_walls(a, part, 8.0, &walls, &err));
    REQUIRE(walls.len >= 2);
    for (size_t i = 1; i < walls.len; i++) CHECK(walls.items[i - 1].mm <= walls.items[i].mm);
    CHECK(fabs(walls.items[0].mm - 0.5) < 1e-6);
    size_t too_thin = 0;
    list_for(Wall, w, &walls) too_thin += wall_too_thin(w);
    CHECK_INT(too_thin, 1); // the upright one
    Json report = json_obj();
    json_set(a, &report, "warnings", json_arr());
    REQUIRE(describe_json(a, part, &report, &err));
    CHECK(str_has(warnings_of(a, &report), S("walls a 0.4 mm nozzle may not print: 0.5 mm at (")));
    CHECK(wall_too_thin(&(Wall){.mm = 0.39, .normal = {0, 0, 1}}));
    CHECK(!wall_too_thin(&(Wall){.mm = 0.4, .normal = {0, 0, -1}}));
    CHECK(wall_too_thin(&(Wall){.mm = 0.79, .normal = {1, 0, 0}}));
    CHECK(!wall_too_thin(&(Wall){.mm = 0.7995, .normal = {1, 0, 0}}));
    arena_free(a);
}

TEST(pieces) {
    Arena *a = arena_new();
    Occ boxes[8];
    for (int i = 0; i < 8; i++) boxes[i] = occ_box((V){20.0 * i, 0, 0}, (V){1 + i % 4, 1, 1});
    Occ all = occ_compound(boxes, 8);
    Json out;
    CHECK(fabs(pieces_of(a, &all, 1, 6, &out) - 20) < 1e-9);
    CHECK_INT(json_len(&out), 7);
    CHECK_INT(number(&out, "0.mm3"), 4);
    CHECK_INT(number(&out, "0.min.0"), 60); // of two as large, the first
    CHECK_INT(number(&out, "1.min.0"), 140);
    CHECK_INT(number(&out, "6.more"), 2);
    const Occ none[1] = {nullptr};
    CHECK(pieces_of(a, none, 1, 6, &out) == 0);
    CHECK_INT(json_len(&out), 0);
    CHECK(pairwise_sum((double[]){1, 2, 3}, 3) == 6);
    double *many = NEW_N(a, double, 1000);
    for (int i = 0; i < 1000; i++) many[i] = i;
    CHECK(pairwise_sum(many, 1000) == 499500);
    arena_free(a);
}

int main(int argc, char **argv) {
    cad_arena = arena_new();
    folder = temp_dir(cad_arena, "cad-measure");
    if (argc == 3 && strcmp(argv[1], "builds") == 0) {
        shard_from = strtoul(argv[2], nullptr, 10) % 4;
        shard_step = 4;
        argc = 2;
    }
    int status = test_run(argc, argv);
    Err err = {};
    remove_tree(cad_arena, folder, &err);
    return status;
}
