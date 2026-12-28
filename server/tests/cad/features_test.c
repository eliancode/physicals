// Holes, cylinders and corners on shapes whose features are known. The golden cases run in inspect_test.c.
#include "cad/internal.h"
#include "test.h"

static Features found_in(Arena *a, Occ s) {
    Features out = {};
    Err err = {};
    if (!features_of(a, s, &out, &err)) die("features: %.*s", STR_ARG(err.msg));
    return out;
}

static Str lines(Arena *a, const Features *found, char letter, int limit) {
    Json list = feature_lines(a, found, letter, limit);
    return json_text(a, &list);
}

static Occ at(Occ s, double x, double y, double z) { return occ_moved(s, mat_move((V){x, y, z})); }

static Occ plate(double x, double y, double z) { return occ_box((V){-x / 2, -y / 2, 0}, (V){x, y, z}); }

TEST(through_and_blind) {
    Arena *a = arena_new();
    Occ tools[] = {at(occ_cylinder(1.7, 9), -10, 0, -3), at(occ_cylinder(1.7, 9), 10, 0, -3),
                   at(occ_cylinder(2.5, 6), 0, 5, 1)};
    Features f = found_in(a, occ_cut(plate(40, 20, 3), tools, 3));
    CHECK_STR(lines(a, &f, 'H', 24), S("[\"2 x 3.4 mm through, 3 long: H1 x=-10 y=0 z=0..3; H2 x=10 y=0 z=0..3\","
                                       "\"5 mm blind, opens +Z, 2 long: H3 x=0 y=5 z=1..3\"]"));
    CHECK_STR(lines(a, &f, 'C', 24), S("[]"));
    CHECK_INT(f.found.len, 3);
    CHECK_STR(str_from(f.found.items[2].id), S("H3"));
    CHECK(f.found.items[0].opens_lo && f.found.items[0].opens_hi && !f.found.items[0].core);
    arena_free(a);
}

TEST(stacked_cone_and_boss) {
    Arena *a = arena_new();
    Occ tools[] = {at(occ_cylinder(1.7, 12), 0, 0, -1), at(occ_cylinder(3.5, 4), 0, 0, 7)};
    Occ counterbored = occ_cut(plate(20, 20, 10), tools, 2);
    Features f = found_in(a, counterbored);
    CHECK_STR(lines(a, &f, 'H', 24), S("[\"3.4 mm through, 10 long (from the -Z end: 3.4 mm for 7, then 7 mm for 3): "
                                       "H1 x=0 y=0 z=0..10\"]"));

    Occ cone = occ_cone(5, 2, 6);
    f = found_in(a, cone);
    CHECK_STR(lines(a, &f, 'C', 24), S("[\"cone 10 to 4 mm, 6 long: C1 x=0 y=0 z=0..6\"]"));

    // A line that is no axis is placed by its two ends, from the one the direction with a positive start leaves.
    Occ pin = occ_moved(occ_cylinder(2, 10), mat_turn((V){0, 0, 0}, (V){1, 0, 0}, 45));
    f = found_in(a, pin);
    CHECK_STR(lines(a, &f, 'C', 24), S("[\"4 mm, 10 long: C1 from (0, -7.07, 7.07) to (0, 0, 0)\"]"));
    arena_free(a);
}

TEST(ring_around_a_core) {
    Arena *a = arena_new();
    Occ inner = at(occ_cylinder(3, 4), 0, 0, 0), outer = occ_cylinder(5, 4);
    Occ gap = occ_cut(outer, &inner, 1);
    Occ groove = at(gap, 0, 0, 3);
    Occ part = occ_cut(plate(20, 20, 5), &groove, 1);
    Features f = found_in(a, part);
    CHECK_STR(lines(a, &f, 'H', 24), S("[\"10 mm ring around a core, 2 long: H1 x=0 y=0 z=3..5\"]"));
    CHECK_STR(lines(a, &f, 'C', 24), S("[\"6 mm, 2 long: C1 x=0 y=0 z=3..5\"]"));
    arena_free(a);
}

TEST(part_round_and_corners) {
    Arena *a = arena_new();
    // A slot: its ends are half circles, which count as features.
    Occ tools[] = {occ_box((V){-5, -2, -1}, (V){10, 4, 8}), at(occ_cylinder(2, 8), -5, 0, -1),
                   at(occ_cylinder(2, 8), 5, 0, -1)};
    Occ slot = occ_join(tools, 3);
    Occ part = occ_cut(plate(30, 10, 4), &slot, 1);
    Features f = found_in(a, part);
    // Both ends of the sweep reach into a degree, so the last bit of an angle decides between 179, 180 and 181.
    REQUIRE(f.found.len == 2);
    list_for(Feature, end, &f.found) {
        CHECK(end->steps.items[0].sweep >= 179 && end->steps.items[0].sweep <= 181 && !end->steps.items[0].full);
        Str text = feature_shape_text(a, end);
        CHECK(str_starts(text, S("4 mm part-round (1")) && str_ends(text, S(" deg) through, 4 long")));
    }
    Json corners = corners_json(a, &f);
    CHECK_STR(json_text(a, &corners), S("{}"));

    // Rounded upright edges are corners, not features.
    Occ box = plate(30, 20, 5), *edges = nullptr;
    int count = occ_subs(box, OCC_EDGE, &edges);
    Occ upright[4];
    int n = 0;
    for (int i = 0; i < count; i++) {
        OccEdge info;
        if (occ_edge_info(edges[i], &info) && info.start.x == info.end.x && info.start.y == info.end.y && n < 4)
            upright[n++] = edges[i];
    }
    REQUIRE(n == 4);
    f = found_in(a, occ_fillet(box, upright, 4, 3));
    CHECK_INT(f.found.len, 0);
    corners = corners_json(a, &f);
    CHECK_STR(json_text(a, &corners), S("{\"outside R3\":4}"));
    arena_free(a);
}

TEST(limits) {
    Arena *a = arena_new();
    Occ tools[30];
    for (int i = 0; i < 30; i++) tools[i] = at(occ_cylinder(1 + 0.1 * (i % 5), 9), 5 + 10.0 * i, 5, -3);
    Features f = found_in(a, occ_cut(occ_box((V){0, 0, 0}, (V){300, 10, 3}), tools, 30));
    CHECK_INT(f.found.len, 30);
    Json list = feature_lines(a, &f, 'H', 3);
    CHECK_INT(json_len(&list), 4);
    CHECK_STR(json_str(json_at(&list, 3)), S("and 2 more kinds"));
    CHECK(str_has(json_str(json_at(&list, 0)), S("6 x 2 mm through")));
    CHECK(str_ends(json_str(json_at(&list, 0)), S("; and 3 more")));
    arena_free(a);
}

TEST(nothing) {
    Arena *a = arena_new();
    Features f = found_in(a, occ_compound(nullptr, 0));
    CHECK_INT(f.found.len, 0);
    CHECK_INT(f.corners.len, 0);
    f = found_in(a, occ_sphere(3));
    CHECK_INT(f.found.len, 0);
    arena_free(a);
}

int main(int argc, char **argv) {
    cad_arena = arena_new();
    return test_run(argc, argv);
}
