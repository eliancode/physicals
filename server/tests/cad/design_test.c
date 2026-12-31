// The design card's file against the recorded ones, and the named sizes read from the source.
#include "cad/_scene.h"
#include "codec/codec.h"

static Str sizes_of(const char *source) {
    Arena *a = lib_arena();
    Json sizes = named_sizes(a, str_from(source));
    return json_text(a, &sizes);
}

#define SIZES(source, want) CHECK_STR(sizes_of(source), S(want))

TEST(named_sizes) {
    SIZES("constexpr double LENGTH = 40;  // X\n", "[{\"name\":\"LENGTH\",\"value\":40,\"note\":\"X\"}]");
    SIZES("constexpr double B = -2.5;  ///  minus  \n", "[{\"name\":\"B\",\"value\":-2.5,\"note\":\"minus\"}]");
    SIZES("static const int N = 0x10; static constexpr float T = 0.1f, U = 1'000u;\n",
          "[{\"name\":\"N\",\"value\":16},{\"name\":\"T\",\"value\":0.1},{\"name\":\"U\",\"value\":1000}]");
    SIZES("const double W = 40, H = W / 2 + 1; // high\n",
          "[{\"name\":\"W\",\"value\":40},{\"name\":\"H\",\"value\":21.0,\"note\":\"high\"}]");
    SIZES("constexpr double X = 5 / 2;\n", "[{\"name\":\"X\",\"value\":2}]"); // as C divides
    SIZES("constexpr int N = 7.9;\nconstexpr double HALF = N / 2;\n",
          "[{\"name\":\"N\",\"value\":7},{\"name\":\"HALF\",\"value\":3}]");
    SIZES("constexpr double A = (1 + 2) * -3 % 2;\n", "[{\"name\":\"A\",\"value\":-1}]");
    SIZES("constexpr double _P = 3;\nconstexpr double Q = _P * 2.0;\n", "[{\"name\":\"Q\",\"value\":6.0}]");
    SIZES("[[maybe_unused]] constexpr double A = 1;\n", "[{\"name\":\"A\",\"value\":1}]");
    // Not a number, not known, not constant, or not at the top.
    SIZES("constexpr double A = sqrt(2), B = 3;\n", "[{\"name\":\"B\",\"value\":3}]");
    SIZES(
        "constexpr double A = M_PI;\nconstexpr double B = 1 / 0;\nconstexpr double C = 1.0 / 0;\nconstexpr double D = 5 % 0;\n",
        "[]");
    SIZES(
        "double a = 1;\nstatic int b = 2;\nconstexpr bool c = true;\nconstexpr char d = 'x';\nconstexpr double e[] = {1, 2};\nconstexpr double f{3};\nconstexpr V g = {1, 2, 3};\nconstexpr double h = 08;\n",
        "[]");
    SIZES(
        "// constexpr double A = 1;\n/* constexpr double B = 2;\n */\nconst char *s = \"; constexpr double C = 3; {\";\nchar q = '{';\nconstexpr double D = 4;\n",
        "[{\"name\":\"D\",\"value\":4}]");
    SIZES("#define OPEN {\n#define TWO \\\n   constexpr double X = 2; {\nconstexpr double Y = 5; // y\n",
          "[{\"name\":\"Y\",\"value\":5,\"note\":\"y\"}]");
    SIZES(
        "Shape part(void) {\n    constexpr double IN = 1;\n    if (IN) { constexpr double DEEP = 2; }\n    constexpr double ALSO = 3;\n}\nconstexpr double OUT = 4;\n",
        "[{\"name\":\"OUT\",\"value\":4}]");
    SIZES("typedef struct { int a; } T;\nstruct S { const int b = 1; };\nconstexpr double A = 1 // open\n;\n",
          "[{\"name\":\"A\",\"value\":1}]");
    SIZES("// a comment that goes on \\\nconstexpr double HIDDEN = 1;\nconstexpr double SEEN = 2; //\n",
          "[{\"name\":\"SEEN\",\"value\":2,\"note\":\"\"}]");
}

TEST(named_sizes_limits) {
    Arena *a = lib_arena();
    Buf source = {};
    for (int i = 0; i < 40; i++) buf_fmt(&source, "constexpr double S%d = %d;\n", i, i);
    Json sizes = named_sizes(a, buf_view(&source));
    CHECK_INT(json_len(&sizes), 30);
    buf_free(&source);
    // The note of the case `sizes`: 80 characters.
    buf_str(&source, S("constexpr int J = 0x10;  //  hex, with a long note "));
    for (int i = 0; i < 100; i++) buf_str(&source, S("ü"));
    sizes = named_sizes(a, buf_view(&source));
    CHECK_INT(utf8_count(json_str(json_get(json_at(&sizes, 0), "note"))), 80);
    buf_free(&source);
}

TEST(named_sizes_of_any_text) {
    static const char *const pieces[] = {"constexpr ", "double ", "int ", "A",  " = ", "1",  "+",  "(",  ")", ";",
                                         "{",          "}",       "\"",   "'",  "/*",  "*/", "//", "\n", "#", "\\",
                                         ",",          "-",       "[[",   "]]", "0x",  "e+", ".",  "%",  "/", "const "};
    Arena *a = arena_new();
    unsigned state = 1;
    for (int round = 0; round < 4000; round++) {
        Buf source = {};
        for (int i = 0; i < 60; i++) {
            state = state * 1103515245U + 12345;
            buf_str(&source, str_from(pieces[(state >> 16) % COUNT_OF(pieces)]));
        }
        Json sizes = named_sizes(a, buf_view(&source));
        CHECK(sizes.type == J_ARR);
        buf_free(&source);
        arena_reset(a);
    }
    Buf deep = {};
    buf_str(&deep, S("constexpr double A = "));
    for (int i = 0; i < 100000; i++) buf_char(&deep, i % 2 ? '(' : '-');
    buf_str(&deep, S("1;"));
    Json sizes = named_sizes(a, buf_view(&deep));
    CHECK_INT(json_len(&sizes), 0);
    buf_free(&deep);
    arena_free(a);
}

// ---- the file -------------------------------------------------------------------------------------------------------

static Json recorded_design(Arena *a, const char *name) {
    Str packed = read_text(a, case_file(a, name, "model/design.json.gz")), text;
    Err err = {};
    if (!reader_all(a, reader_gzip(a, reader_mem(a, packed)), 64 << 20, &text, &err)) die("%.*s", STR_ARG(err.msg));
    return parse_text(a, text);
}

typedef struct Shape3 {
    double lo[3], hi[3], area, volume, edges;
} Shape3;

static V point_of(const Json *array, size_t i) {
    return (V){number_in(json_at(array, 3 * i)), number_in(json_at(array, 3 * i + 1)),
               number_in(json_at(array, 3 * i + 2))};
}

static Shape3 mesh_of(const Json *kind) {
    const Json *positions = json_get(kind, "positions"), *triangles = json_get(kind, "triangles"),
               *edges = json_get(kind, "edges");
    Shape3 out = {.lo = {INFINITY, INFINITY, INFINITY}, .hi = {-INFINITY, -INFINITY, -INFINITY}};
    for (size_t i = 0; i < json_len(positions) / 3; i++) {
        V p = point_of(positions, i);
        const double v[3] = {p.x, p.y, p.z};
        for (int k = 0; k < 3; k++) out.lo[k] = fmin(out.lo[k], v[k]), out.hi[k] = fmax(out.hi[k], v[k]);
    }
    for (size_t i = 0; i + 2 < json_len(triangles); i += 3) {
        V p[3];
        for (int k = 0; k < 3; k++) p[k] = point_of(positions, (size_t)number_in(json_at(triangles, i + (size_t)k)));
        V normal = v_cross(v_sub(p[1], p[0]), v_sub(p[2], p[0]));
        out.area += v_length(normal) / 2;
        out.volume += v_dot(p[0], v_cross(p[1], p[2])) / 6;
    }
    for (size_t i = 0; i + 1 < json_len(edges) / 3; i += 2)
        out.edges += v_length(v_sub(point_of(edges, i + 1), point_of(edges, i)));
    return out;
}

static void check_mesh(const Json *want, const Json *got) {
    CHECK_INT(json_len(got), json_len(want));
    for (size_t i = 0; i < json_len(want) && i < json_len(got); i++)
        CHECK_STR(got->obj.fields[i].key, want->obj.fields[i].key);
    const char *const equal[] = {"name", "count", "colour", "size", "bought", "face_names"};
    for (size_t i = 0; i < COUNT_OF(equal); i++) CHECK_NEAR(json_get(want, equal[i]), json_get(got, equal[i]));
    CHECK_INT(json_len(json_get(got, "faces")), json_len(json_get(want, "faces")));
    double triangles = (double)json_len(json_get(want, "triangles")) / 3,
           ours = (double)json_len(json_get(got, "triangles")) / 3;
    if (fabs(ours - triangles) > 0.15 * triangles) CHECK_FAILED("%g triangles, want %g", ours, triangles);
    const Json *starts = json_get(got, "faces");
    for (size_t i = 0; i < json_len(starts); i++)
        CHECK(number_in(json_at(starts, i)) < ours &&
              (i == 0 ? number_in(json_at(starts, 0)) == 0
                      : number_in(json_at(starts, i)) > number_in(json_at(starts, i - 1))));
    Shape3 a = mesh_of(want), b = mesh_of(got);
    for (int k = 0; k < 3; k++) CHECK(fabs(a.lo[k] - b.lo[k]) <= 0.011 && fabs(a.hi[k] - b.hi[k]) <= 0.011);
    if (fabs(a.area - b.area) > 0.01 * a.area) CHECK_FAILED("area %g, want %g", b.area, a.area);
    if (fabs(a.volume - b.volume) > 0.02 * fabs(a.volume)) CHECK_FAILED("volume %g, want %g", b.volume, a.volume);
    if (fabs(a.edges - b.edges) > 0.01 * a.edges) CHECK_FAILED("outlines %g long, want %g", b.edges, a.edges);
}

static void check_design(Arena *a, const char *name) {
    Json want = recorded_design(a, name);
    Assembly of = {};
    CheckedPlans plans = {.moves = json_arr(), .steps = json_arr(), .buy = json_arr(), .tools = json_arr()};
    if (case_has(a, name, "model/scene.json")) {
        Scene scene = scene_load(a, name);
        of = scene.of;
        plans = scene.plans;
    } else { // one part: the whole shape, where it stands
        Occ shape = occ_read_brep(case_file(a, name, "model/shape.brep").ptr);
        REQUIRE(shape != nullptr);
        const Json *kind = json_at(json_get(&want, "kinds"), 0);
        of.whole = shape;
        list_push(a, &of.kinds,
                  (CadKind){json_str(json_get(&want, "name")), shape, json_str(json_get(kind, "colour")), 1});
        list_push(a, &of.instances, (CadInstance){.kind = 0, .place = mat_identity()});
    }
    Json report = json_obj(), bbox = json_obj();
    json_set(a, &report, "name", *json_get(&want, "name"));
    json_set(a, &bbox, "size", *json_get(&want, "size"));
    json_set(a, &report, "bbox", bbox);
    json_set(a, &report, "warnings", *json_get(&want, "warnings"));

    Str folder = temp_dir(a, "design"), path = path_join(a, folder, S("design.json"));
    Err err = {};
    if (!design_write(a, &of, &plans, *json_get(&want, "sizes"), &report, path, &err)) {
        CHECK_FAILED("%.*s", STR_ARG(err.msg));
        return;
    }
    Json got = parse_text(a, read_text(a, path));
    CHECK_INT(json_len(&got), json_len(&want));
    for (size_t i = 0; i < json_len(&want) && i < json_len(&got); i++) {
        Str key = want.obj.fields[i].key;
        CHECK_STR(got.obj.fields[i].key, key);
        if (str_eq(key, S("kinds"))) {
            const Json *kinds = &want.obj.fields[i].value, *ours = json_get(&got, "kinds");
            CHECK_INT(json_len(ours), json_len(kinds));
            for (size_t k = 0; k < json_len(kinds) && k < json_len(ours); k++)
                check_mesh(json_at(kinds, k), json_at(ours, k));
        } else {
            CHECK_NEAR(&want.obj.fields[i].value, json_get_str(&got, key));
        }
    }
    remove_tree(a, folder, &err);
}

TEST(recorded_designs) {
    Arena *a = lib_arena();
    StrList names = case_names(a);
    int cases = 0;
    list_for(Str, name, &names) {
        if (!case_has(a, name->ptr, "model/design.json.gz")) continue;
        test_context = name->ptr;
        check_design(a, name->ptr);
        cases++;
    }
    CHECK_INT(cases, 11);
}

// The clashes join the other warnings, once.
TEST(clashes_are_among_the_warnings) {
    Arena *a = lib_arena();
    Assembly of = {};
    Occ cube = occ_box((V){0, 0, 0}, (V){5, 5, 5});
    list_push(a, &of.kinds, (CadKind){S("part"), cube, STR_NONE, 1});
    list_push(a, &of.instances, (CadInstance){.kind = 0, .place = mat_identity()});
    CheckedPlans plans = {.moves = json_arr(), .steps = json_arr(), .buy = json_arr(), .tools = json_arr()};
    Json report = parse_text(
        a,
        S("{\"name\":\"part\",\"bbox\":{\"size\":[5,5,5]},\"warnings\":[\"thin\",\"a overlaps b\"],\"clashes\":[\"a overlaps b\",\"c\"]}"));
    Str folder = temp_dir(a, "design"), path = path_join(a, folder, S("design.json"));
    Err err = {};
    REQUIRE(design_write(a, &of, &plans, json_arr(), &report, path, &err));
    Json got = parse_text(a, read_text(a, path));
    const Json *warnings = json_get(&got, "warnings");
    CHECK_STR(json_text(a, warnings), S("[\"thin\",\"a overlaps b\",\"c\"]"));
    CHECK(!design_write(a, &of, &plans, json_arr(), &report, S("/no/such/folder/design.json"), &err));
    CHECK(str_has(err.msg, S("/no/such/folder/design.json")));
    remove_tree(a, folder, &err);
}

TEST_MAIN
