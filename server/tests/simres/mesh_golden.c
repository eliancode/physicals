// The outer surface, line strips, cell-to-point, the tensor math and step picking against the Rust goldens.
#include "_convert_data.c"

#include "test.h"
#include <math.h>
#include <unistd.h>

// Byte for byte, showing where the two part.
static void data_same(Str got, Str want) {
    size_t at = 0;
    while (at < got.len && at < want.len && got.ptr[at] == want.ptr[at]) at++;
    test_checks++;
    if (at == got.len && at == want.len) return;
    size_t from = at > 80 ? at - 80 : 0;
    Str g = str_sub(got, from, at + 80), w = str_sub(want, from, at + 80);
    CHECK_FAILED("differs at byte %zu (%zu and %zu long)\n   got  %.*s\n   want %.*s", at, got.len, want.len,
                 STR_ARG(g), STR_ARG(w));
}

static void same(Arena *a, Str got, const char *file) {
    Str want = golden_read(a, file);
    data_same(got, str_sub(want, 0, want.len - (str_ends(want, S("\n")) ? 1 : 0)));
}

// As `same`, but a number may differ in its last digit: the sine and its like are not exact, and each system's library
// rounds in its own way.
static bool close_to(const Json *a, const Json *b) {
    if (a->type != b->type) return false;
    if (a->type == J_FLOAT) return fabs(a->f - b->f) <= 1e-13 * fabs(b->f) + 1e-13;
    if (a->type != J_ARR && a->type != J_OBJ) return json_eq(a, b);
    if (json_len(a) != json_len(b)) return false;
    for (size_t i = 0; i < json_len(a); i++) {
        bool arr = a->type == J_ARR;
        if (!arr && !str_eq(a->obj.fields[i].key, b->obj.fields[i].key)) return false;
        if (!close_to(arr ? json_at(a, i) : &a->obj.fields[i].value, arr ? json_at(b, i) : &b->obj.fields[i].value))
            return false;
    }
    return true;
}

static void nearly_same(Arena *a, Str got, const char *file) {
    Str want = str_trim(golden_read(a, file));
    Json g, w;
    Err err = {};
    test_checks++;
    if (!json_parse(a, got, &g, &err) || !json_parse(a, want, &w, &err) || !close_to(&g, &w)) data_same(got, want);
}

static StrList case_names(Arena *a, const char *group) {
    StrList names = {};
    Err err = {};
    if (!list_dir(a, golden(a, group), &names, &err)) die("%.*s", STR_ARG(err.msg));
    return names;
}

TEST(surfaces) {
    Arena *a = arena_new();
    StrList names = case_names(a, "sim-results/cases/mesh");
    CHECK(names.len >= 20);
    list_for(Str, name, &names) {
        test_context = str_c(a, *name);
        Str folder = str_fmt(a, "sim-results/cases/mesh/%.*s/surface", STR_ARG(*name));
        Str in = golden(a, str_c(a, str_fmt(a, "%.*s/in.vtu", STR_ARG(folder))));
        Dataset d = {};
        Err err = {};
        if (!read_dataset(a, in, &d, &err)) {
            CHECK_FAILED("%.*s", STR_ARG(err.msg));
            continue;
        }
        Surface s;
        boundary_surface(a, &d, &s);
        U32Lists strips;
        line_strips(a, &d, &strips);
        Buf out = {};
        JsonWriter w = jw_text(&out);
        jw_obj(&w);
        jw_key(&w, S("triangles"));
        jw_arr(&w);
        list_for(Tri, t, &s.triangles) data_ids(&w, t->v, 3);
        jw_arr_end(&w);
        jw_key(&w, S("cells"));
        data_ids(&w, s.cells.items, s.cells.len);
        jw_key(&w, S("line_strips"));
        jw_arr(&w);
        list_for(U32List, l, &strips) data_ids(&w, l->items, l->len);
        jw_arr_end(&w);
        jw_obj_end(&w);
        same(a, buf_view(&out), str_c(a, str_fmt(a, "%.*s/expected.json", STR_ARG(folder))));
        buf_free(&out);
    }
    arena_free(a);
}

TEST(tensors) {
    Arena *a = arena_new();
    Str args = golden_read(a, "sim-results/cases/math/tensors/args.json");
    F64List flat = data_numbers(a, args, "sym"), full = data_numbers(a, args, "full");
    REQUIRE(flat.len > 0 && flat.len % 6 == 0 && full.len > 0 && full.len % 9 == 0);
    static const struct {
        const char *name;
        ComponentKind kind;
    } comps[] = {{"von_mises", COMP_VON_MISES},
                 {"max_principal", COMP_MAX_PRINCIPAL},
                 {"min_principal", COMP_MIN_PRINCIPAL},
                 {"magnitude", COMP_MAGNITUDE},
                 {"auto", COMP_AUTO}};
    Buf out = {};
    JsonWriter w = jw_text(&out);
    jw_obj(&w);
    for (int which = 0; which < 2; which++) {
        Array array = {.name = S("s"), .components = which ? 9 : 6, .values = which ? full : flat};
        for (size_t c = 0; c < COUNT_OF(comps); c++) {
            F64List v;
            Err err = {};
            REQUIRE(array_scalar(a, &array, (Component){comps[c].kind, 0}, &v, &err));
            jw_key(&w, str_fmt(a, "%s_%s", which ? "full" : "sym", comps[c].name));
            data_nums(&w, v.items, v.len);
        }
    }
    jw_key(&w, S("principal"));
    jw_arr(&w);
    for (size_t i = 0; i < flat.len; i += 6) {
        double pair[2];
        principal_stresses(flat.items + i, &pair[0], &pair[1]);
        data_nums(&w, pair, 2);
    }
    jw_arr_end(&w);
    jw_obj_end(&w);
    nearly_same(a, buf_view(&out), "sim-results/cases/math/tensors/expected.json");
    buf_free(&out);
    arena_free(a);
}

TEST(cell_to_point_golden) {
    Arena *a = arena_new();
    Dataset d = data_new(a);
    for (int i = 0; i < 5; i++) data_point(a, &d, i, 0, 0);
    data_cell(a, &d, CELL_LINE, (uint32_t[]){0, 1}, 2);
    data_cell(a, &d, CELL_LINE, (uint32_t[]){1, 2}, 2);
    Str args = golden_read(a, "sim-results/cases/math/cell_to_point/args.json");
    Array in = {.name = S("v"), .components = 2, .values = data_numbers(a, args, "values")}, out;
    REQUIRE(in.values.len == 4);
    cell_to_point(a, &d, &in, &out);
    Buf b = {};
    JsonWriter w = jw_text(&b);
    jw_obj(&w);
    jw_key(&w, S("values"));
    data_nums(&w, out.values.items, out.values.len);
    jw_obj_end(&w);
    same(a, buf_view(&b), "sim-results/cases/math/cell_to_point/expected.json");
    buf_free(&b);
    arena_free(a);
}

TEST(pick_steps_golden) {
    Arena *a = arena_new();
    F64List pairs = data_numbers(a, golden_read(a, "sim-results/cases/math/pick_steps/args.json"), "total_count");
    REQUIRE(pairs.len > 0 && pairs.len % 2 == 0);
    Buf b = {};
    JsonWriter w = jw_text(&b);
    jw_obj(&w);
    jw_key(&w, S("picked"));
    jw_arr(&w);
    for (size_t i = 0; i < pairs.len; i += 2) {
        SizeList picked;
        pick_steps(a, (size_t)pairs.items[i], (size_t)pairs.items[i + 1], &picked);
        jw_arr(&w);
        list_for(size_t, s, &picked) jw_u64(&w, *s);
        jw_arr_end(&w);
    }
    jw_arr_end(&w);
    jw_obj_end(&w);
    same(a, buf_view(&b), "sim-results/cases/math/pick_steps/expected.json");
    buf_free(&b);
    arena_free(a);
}

TEST_MAIN
