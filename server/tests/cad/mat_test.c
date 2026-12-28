#include "cad/internal.h"
#include "test.h"
#include <math.h>

static bool near(V a, V b) { return fabs(a.x - b.x) < 1e-12 && fabs(a.y - b.y) < 1e-12 && fabs(a.z - b.z) < 1e-12; }
#define CHECK_V(got, ...) CHECK(near((got), (V){__VA_ARGS__}))

TEST(vectors) {
    CHECK_V(v_add((V){1, 2, 3}, (V){4, 5, 6}), 5, 7, 9);
    CHECK_V(v_sub((V){4, 5, 6}, (V){1, 2, 3}), 3, 3, 3);
    CHECK_V(v_scale((V){1, -2, 3}, 2), 2, -4, 6);
    CHECK(v_dot((V){1, 2, 3}, (V){4, 5, 6}) == 32);
    CHECK_V(v_cross((V){1, 0, 0}, (V){0, 1, 0}), 0, 0, 1);
    CHECK(v_length((V){2, 3, 6}) == 7);
    CHECK_V(v_unit((V){0, 0, 5}), 0, 0, 1);
    CHECK_V(v_unit((V){0, 0, 0}), 0, 0, 0);
}

TEST(turning_is_counterclockwise_when_the_axis_points_at_you) {
    Mat z = mat_turn((V){0, 0, 0}, (V){0, 0, 2}, 90);
    CHECK_V(mat_point(z, (V){1, 0, 0}), 0, 1, 0);
    CHECK(z.m[0][0] == 0 && z.m[1][0] == 1); // quarter turns are exact
    CHECK_V(mat_point(mat_turn((V){0}, (V){1, 0, 0}, 90), (V){0, 1, 0}), 0, 0, 1);
    CHECK_V(mat_point(mat_turn((V){0}, (V){0, 1, 0}, 90), (V){0, 0, 1}), 1, 0, 0);
    CHECK_V(mat_point(mat_turn((V){0}, (V){0, 0, 1}, -90), (V){1, 0, 0}), 0, -1, 0);
    CHECK_V(mat_point(mat_turn((V){0}, (V){0, 0, 1}, 450), (V){1, 0, 0}), 0, 1, 0);
    CHECK_V(mat_point(mat_turn((V){10, 0, 0}, (V){0, 0, 1}, 180), (V){11, 2, 3}), 9, -2, 3);
    CHECK_V(mat_point(mat_turn((V){0}, (V){1, 1, 1}, 120), (V){1, 0, 0}), 0, 1, 0);
    CHECK_V(mat_direction(mat_turn((V){5, 5, 5}, (V){0, 0, 1}, 90), (V){1, 0, 0}), 0, 1, 0);
}

TEST(places_turn_about_their_own_axes_then_move) {
    // Intrinsic XYZ: R = Rx Ry Rz, so (1, 0, 0) with turn (90, 0, 90) goes to Rx(Rz(x)) = Rx(y) = z.
    Mat m = mat_place((Place){{1, 2, 3}, {90, 0, 90}});
    CHECK_V(mat_point(m, (V){1, 0, 0}), 1, 2, 4);
    Mat back = mat_mul(mat_inverse(m), m);
    CHECK_V(mat_point(back, (V){7, -8, 9}), 7, -8, 9);
    CHECK_V(mat_point(mat_inverse(mat_place((Place){{4, 5, 6}, {10, 20, 30}})),
                      mat_point(mat_place((Place){{4, 5, 6}, {10, 20, 30}}), (V){1, 1, 1})),
            1, 1, 1);
    CHECK_V(mat_point(mat_mul(mat_move((V){1, 0, 0}), mat_turn((V){0}, (V){0, 0, 1}, 90)), (V){1, 0, 0}), 1, 1, 0);
    CHECK_V(mat_point(mat_identity(), (V){1, 2, 3}), 1, 2, 3);
}

TEST(rounding_as_python) {
    CHECK(round_to(2.675, 2) == 2.67); // the binary value is below the tie
    CHECK(round_to(0.125, 2) == 0.12);
    CHECK(round_to(2.5, 0) == 2.0);
    CHECK(round_to(3.5, 0) == 4.0);
    CHECK(round_to(1.0005, 3) == 1.0);
    CHECK(round_to(-1.23456, 3) == -1.235);
    CHECK(!signbit(round_to(-0.0001, 2)));
    CHECK(!signbit(round_to(-0.0, 2)));
    CHECK(round_to(1e300, 2) == 1e300);
    CHECK(isnan(round_to(NAN, 2)));
    CHECK(isinf(round_to(-INFINITY, 2)));
}

TEST(numbers_as_text) {
    Arena *a = arena_new();
    CHECK_STR(num_text(a, 12.5, 3), S("12.5"));
    CHECK_STR(num_text(a, 40, 3), S("40"));
    CHECK_STR(num_text(a, 0.0004, 3), S("0"));
    CHECK_STR(num_text(a, -0.0004, 3), S("0"));
    CHECK_STR(num_text(a, -1.5, 3), S("-1.5"));
    CHECK_STR(num_text(a, 1.0 / 3, 2), S("0.33"));
    CHECK_STR(num_text(a, 100, 0), S("1")); // as _num does: it strips zeros also without a point
    CHECK_STR(num_text(a, 0, 0), S("0"));
    CHECK_STR(num_text(a, 1234567, 3), S("1234567"));
    CHECK_STR(num_text(a, NAN, 2), S("nan"));
    CHECK_STR(num_text(a, -INFINITY, 2), S("-inf"));
    CHECK_STR(at_text(a, (V){1, -2.5, 0.001}), S("(1, -2.5, 0)"));
    CHECK_STR(axis_name(a, (V){0, 0, -1}), S("Z"));
    CHECK_STR(axis_name(a, (V){1, 0, 0}), S("X"));
    CHECK_STR(axis_name(a, (V){0, 0.999999, 0}), S("Y"));
    CHECK_STR(axis_name(a, (V){0.6, 0.8, 0}), S("(0.6, 0.8, 0)"));
    Json p = point_json(a, (V){1.005, -0.001, 3}, 2);
    CHECK_STR(json_text(a, &p), S("[1.0,0.0,3.0]"));
    arena_free(a);
}

TEST_MAIN
