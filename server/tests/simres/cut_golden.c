// Plane sections and streamlines against the Rust goldens.
#include "_convert_data.c"

#include "test.h"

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

static StrList case_names(Arena *a, const char *group) {
    StrList names = {};
    Err err = {};
    if (!list_dir(a, golden(a, group), &names, &err)) die("%.*s", STR_ARG(err.msg));
    return names;
}

static const char *in_case(Arena *a, const char *group, Str name, const char *file) {
    return str_c(a, str_fmt(a, "sim-results/cases/%s/%.*s/%s", group, STR_ARG(name), file));
}

static void points(JsonWriter *w, const P3 *p, size_t n) {
    jw_arr(w);
    for (size_t i = 0; i < n; i++) data_nums(w, p[i].v, 3);
    jw_arr_end(w);
}

TEST(sections) {
    Arena *a = arena_new();
    StrList names = case_names(a, "sim-results/cases/cut");
    CHECK(names.len >= 20);
    list_for(Str, name, &names) {
        test_context = str_c(a, *name);
        Str args = golden_read(a, in_case(a, "cut", *name, "args.json"));
        Dataset d = {};
        Err err = {};
        if (!read_dataset(a, golden(a, in_case(a, "cut", *name, "in.vtu")), &d, &err)) {
            CHECK_FAILED("%.*s", STR_ARG(err.msg));
            continue;
        }
        Buf out = {};
        JsonWriter w = jw_text(&out);
        jw_obj(&w);
        jw_key(&w, S("sections"));
        jw_arr(&w);
        // Each plane is {"origin":[..],"normal":[..]}.
        size_t planes = 0;
        for (Str rest = args; str_find(rest, S("\"origin\":")) >= 0; planes++) {
            rest = str_from_pos(rest, (size_t)str_find(rest, S("\"origin\":")));
            F64List origin = data_numbers(a, rest, "origin"), normal = data_numbers(a, rest, "normal");
            rest = str_from_pos(rest, 9);
            CutPlane plane = {};
            memcpy(plane.origin.v, origin.items, sizeof(plane.origin.v));
            memcpy(plane.normal.v, normal.items, sizeof(plane.normal.v));
            Section s;
            plane_section(a, &d, plane, &s);
            jw_obj(&w);
            jw_key(&w, S("origin"));
            data_nums(&w, plane.origin.v, 3);
            jw_key(&w, S("normal"));
            data_nums(&w, plane.normal.v, 3);
            jw_key(&w, S("positions"));
            points(&w, s.positions.items, s.positions.len);
            jw_key(&w, S("interp"));
            jw_arr(&w);
            list_for(CutPoint, p, &s.interp) {
                jw_arr(&w);
                jw_u64(&w, p->a);
                jw_u64(&w, p->b);
                data_num(&w, p->t);
                jw_arr_end(&w);
            }
            jw_arr_end(&w);
            jw_key(&w, S("triangles"));
            jw_arr(&w);
            list_for(Tri, t, &s.triangles) data_ids(&w, t->v, 3);
            jw_arr_end(&w);
            jw_key(&w, S("skipped_cells"));
            jw_u64(&w, s.skipped_cells);
            jw_obj_end(&w);
        }
        CHECK(planes > 0);
        jw_arr_end(&w);
        jw_obj_end(&w);
        same(a, buf_view(&out), in_case(a, "cut", *name, "expected.json"));
        buf_free(&out);
    }
    arena_free(a);
}

TEST(streamline_cases) {
    Arena *a = arena_new();
    StrList names = case_names(a, "sim-results/cases/streamlines");
    CHECK(names.len >= 18);
    list_for(Str, name, &names) {
        test_context = str_c(a, *name);
        Str args = golden_read(a, in_case(a, "streamlines", *name, "args.json"));
        Str expected = golden_read(a, in_case(a, "streamlines", *name, "expected.json"));
        Dataset d = {};
        Err err = {};
        Json j = {};
        if (!read_dataset(a, golden(a, in_case(a, "streamlines", *name, "in.vtu")), &d, &err) ||
            !json_parse(a, args, &j, &err)) {
            CHECK_FAILED("%.*s", STR_ARG(err.msg));
            continue;
        }
        F64List values = data_numbers(a, expected, "velocity_values"), seeds = data_numbers(a, args, "seeds");
        P3List velocity = {};
        for (size_t i = 0; i + 2 < values.len; i += 3)
            list_push(a, &velocity, (P3){{values.items[i], values.items[i + 1], values.items[i + 2]}});
        uint64_t max_steps = 0;
        StreamOptions o = {.both_directions = json_bool(json_get(&j, "both_directions"), false)};
        CHECK(json_u64(json_get(&j, "max_steps"), &max_steps));
        CHECK(json_f64(json_get(&j, "step_fraction"), &o.step_fraction));
        o.max_steps = max_steps;
        for (size_t i = 0; i + 2 < seeds.len; i += 3)
            list_push(a, &o.seeds, (P3){{seeds.items[i], seeds.items[i + 1], seeds.items[i + 2]}});
        StreamlineList lines;
        streamlines(a, &d, &velocity, &o, &lines);

        Buf out = {};
        JsonWriter w = jw_text(&out);
        jw_obj(&w);
        jw_key(&w, S("velocity_values"));
        points(&w, velocity.items, velocity.len);
        jw_key(&w, S("lines"));
        jw_arr(&w);
        list_for(Streamline, l, &lines) {
            jw_obj(&w);
            jw_key(&w, S("points"));
            points(&w, l->points.items, l->points.len);
            jw_key(&w, S("weights"));
            jw_arr(&w);
            list_for(WeightList, ws, &l->weights) {
                jw_arr(&w);
                list_for(Weight, one, ws) {
                    jw_arr(&w);
                    jw_u64(&w, one->point);
                    data_num(&w, one->w);
                    jw_arr_end(&w);
                }
                jw_arr_end(&w);
            }
            jw_arr_end(&w);
            jw_obj_end(&w);
        }
        jw_arr_end(&w);
        jw_obj_end(&w);
        same(a, buf_view(&out), in_case(a, "streamlines", *name, "expected.json"));
        buf_free(&out);
    }
    arena_free(a);
}

TEST_MAIN
