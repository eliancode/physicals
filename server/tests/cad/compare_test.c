// `compare` against its goldens, and `fit` on bodies whose gaps are known.
#include "cad/_cases.h"

TEST(goldens) {
    Arena *a = arena_new();
    RunList runs = cases_runs(a, "compare_", 0, 1);
    CHECK(runs.len >= 5);
    list_for(Run, run, &runs) {
        test_context = str_c(a, str_fmt(a, "%.*s %.*s", STR_ARG(run->name), STR_ARG(run->id)));
        Occ was, now;
        Json got;
        Err err = {};
        REQUIRE(step_load(a, cases_flag(run, "--old"), &was, &err));
        REQUIRE(step_load(a, cases_flag(run, "--new"), &now, &err));
        REQUIRE(compare_json(a, was, now, &got, &err));
        Json answer = json_obj();
        json_set(a, &answer, "ok", json_from_bool(true));
        for (size_t i = 0; i < got.obj.len; i++)
            json_set_str(a, &answer, got.obj.fields[i].key, got.obj.fields[i].value);
        Buf why = {};
        test_checks++;
        if (!json_near(json_get(&run->recorded, "answer"), &answer, &why))
            CHECK_FAILED("\n%.*s", (int)why.len, why.ptr);
        buf_free(&why);
    }
    arena_free(a);
}

static Str compared(Arena *a, Occ was, Occ now) {
    Json got;
    Err err = {};
    if (!compare_json(a, was, now, &got, &err)) return err.msg;
    return json_text(a, &got);
}

TEST(changes) {
    Arena *a = arena_new();
    Occ plate = occ_box((V){-10, -10, 0}, (V){20, 20, 4});
    Occ pin = occ_moved(occ_cylinder(2, 8), mat_move((V){0, 0, -2}));
    Occ drilled = occ_cut(plate, &pin, 1);
    CHECK_STR(compared(a, plate, plate), S("{\"volume_mm3\":[1600.0,1600.0],\"same_shape\":true}"));
    CHECK_STR(compared(a, plate, drilled),
              S("{\"volume_mm3\":[1600.0,1549.73],\"material_added\":[],\"material_removed\":[{\"mm3\":50.265,"
                "\"min\":[-2.0,-2.0,0.0],\"max\":[2.0,2.0,4.0]}],\"features_new\":[\"hole 4 mm through, 4 long: "
                "x=0 y=0 z=0..4\"]}"));
    // Bodies that are apart: everything goes and everything comes.
    Occ away = occ_moved(plate, mat_move((V){100, 0, 0}));
    Json got;
    Err err = {};
    REQUIRE(compare_json(a, plate, away, &got, &err));
    CHECK_INT(json_len(json_get(&got, "material_added")), 1);
    CHECK_INT(json_len(json_get(&got, "material_removed")), 1);
    CHECK(!json_get(&got, "features_new"));
    arena_free(a);
}

// More than twelve new features are cut short, with their number.
TEST(many_features) {
    Arena *a = arena_new();
    Occ plate = occ_box((V){0, 0, 0}, (V){150, 10, 3});
    Occ pins[14];
    for (int i = 0; i < 14; i++) pins[i] = occ_moved(occ_cylinder(1.5, 6), mat_move((V){5 + 10.0 * i, 5, -1}));
    Occ drilled = occ_cut(plate, pins, 14);
    Json got;
    Err err = {};
    REQUIRE(compare_json(a, plate, drilled, &got, &err));
    const Json *new_ones = json_get(&got, "features_new");
    CHECK_INT(json_len(new_ones), 13);
    CHECK_STR(json_str(json_at(new_ones, 12)), S("and 2 more"));
    CHECK_INT(json_len(json_get(&got, "material_removed")), 7); // six pieces and how many more
    CHECK_INT(json_len(json_get(&got, "features_gone")), 0);
    arena_free(a);
}

static Str fitted(Arena *a, Occ part, Occ other) {
    Json got;
    Err err = {};
    if (!fit_json(a, part, other, &got, &err)) return err.msg;
    return json_text(a, &got);
}

TEST(fit) {
    Arena *a = arena_new();
    Occ part = occ_box((V){0, 0, 0}, (V){10, 10, 10});
    // Far enough that no ray reaches: the distance is given instead.
    Occ far_away = occ_box((V){30, 0, 0}, (V){10, 10, 10});
    CHECK_STR(fitted(a, part, far_away), S("{\"overlap_mm3\":0.0,\"nearest_mm\":20.0,\"gaps\":[]}"));
    // Touching: the boxes meet, nothing is shared, and the one face pair is at no distance.
    Occ touching = occ_box((V){10, 0, 0}, (V){10, 10, 10});
    CHECK_STR(fitted(a, part, touching),
              S("{\"overlap_mm3\":0,\"gaps\":[{\"face\":\"flat x=10 facing -X\",\"gap_mm\":[0.0,0.0],"
                "\"covered\":\"100%\"}]}"));
    Occ inside = occ_box((V){8, 0, 0}, (V){10, 10, 10});
    Json got;
    Err err = {};
    REQUIRE(fit_json(a, part, inside, &got, &err));
    CHECK_INT(json_len(json_get(&got, "overlaps_at")), 1);
    double volume = 0, low = 0;
    json_f64(json_get(&got, "overlap_mm3"), &volume);
    CHECK(volume == 200);
    json_f64(json_path(&got, "gaps.0.gap_mm.0"), &low);
    CHECK(low == -2);
    CHECK_STR(json_str(json_path(&got, "gaps.0.face")), S("flat x=8 facing -X"));
    // Faces that are not flat are named by their surface.
    Occ round = occ_moved(occ_cylinder(3, 4), mat_move((V){5, 5, 11}));
    REQUIRE(fit_json(a, part, round, &got, &err));
    Str all = json_text(a, &got);
    CHECK(str_has(all, S("flat z=11 facing -Z")));
    Occ ball = occ_moved(occ_sphere(2), mat_move((V){5, 5, 13}));
    CHECK(str_has(fitted(a, part, ball), S("sphere surface near (")));
    Occ peg = occ_moved(occ_cylinder(3, 8), mat_move((V){13, 5, 1}));
    CHECK(str_has(fitted(a, part, peg), S("round 6 mm along Z x=13 y=5")));
    arena_free(a);
}

int main(int argc, char **argv) {
    cad_arena = arena_new();
    return test_run(argc, argv);
}
