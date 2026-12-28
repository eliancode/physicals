// cad.h as a part uses it: sizes, places and volumes against their formulas, and every message.
#include "_cad.h"

// The example in the guide at the top of cad.h, word for word.
constexpr double LENGTH = 40; // X
constexpr double WALL = 3;    // foot and upright
constexpr double HOLE = 3.4;  // for M3 screws

Shape part(void) {
    Shape bracket = join(box(LENGTH, 20, WALL), move(box(WALL, 20, 30), WALL / 2 - LENGTH / 2, 0, 0));
    Shape hole = cylinder(HOLE / 2, WALL);
    for (int i = 0; i < 2; i++) bracket = cut(bracket, move(hole, -5 + 20 * i, 0, 0));
    return bracket;
}

CAD_TEST(the_example_of_the_guide) {
    Shape s = part();
    CHECK_NEAR(volume(s), 40 * 20 * 3 + 3 * 20 * 27 - 2 * M_PI * 1.7 * 1.7 * 3, 1e-6);
    CHECK_INT(bodies(s), 1);
    CHECK_BOUNDS(s, -20, -10, 0, 20, 10, 30);
}

CAD_TEST(boxes) {
    Shape box = box(10, 20, 30); // a variable named like the function
    CHECK_NEAR(volume(box), 6000, 1e-6);
    CHECK_NEAR(area(box), 2 * (200 + 300 + 600), 1e-6);
    CHECK_BOUNDS(box, -5, -10, 0, 5, 10, 30);
    CHECK_INT(faces_count(faces(box)), 6);
    CHECK_INT(edges_count(edges(box)), 12);
    Shape block = block(V(4, 2, 8), V(1, 6, 3));
    CHECK_NEAR(volume(block), 60, 1e-9);
    CHECK_BOUNDS(block, 1, 2, 3, 4, 6, 8);

    CHECK_NEAR(volume(rounded_box(20, 10, 5, 2)), (200 - (4 - M_PI) * 4) * 5, 1e-6);
    CHECK_NEAR(volume(rounded_box(20, 10, 5, 5)), (200 - (4 - M_PI) * 25) * 5, 1e-6); // round ends
    CHECK_NEAR(volume(rounded_box(10, 10, 5, 5)), M_PI * 25 * 5, 1e-6);               // a cylinder
    CHECK_NEAR(volume(rounded_box(10, 10, 5, 0)), 500, 1e-6);
    CHECK_BOUNDS(rounded_box(20, 10, 5, 2), -10, -5, 0, 10, 5, 5);
    CHECK_INT(bodies(rounded_box(20, 10, 5, 2)), 1);
}

CAD_TEST(round_solids) {
    CHECK_NEAR(volume(cylinder(3, 10)), M_PI * 90, 1e-6);
    CHECK_BOUNDS(cylinder(3, 10), -3, -3, 0, 3, 3, 10);
    CHECK_NEAR(volume(tube(5, 3, 10)), M_PI * 16 * 10, 1e-6);
    CHECK_BOUNDS(tube(5, 3, 10), -5, -5, 0, 5, 5, 10);
    CHECK_NEAR(volume(cone(5, 2, 9)), M_PI * 3 * (25 + 10 + 4), 1e-6);
    CHECK_NEAR(volume(cone(4, 0, 3)), M_PI * 16, 1e-6);
    CHECK_NEAR(volume(cone(0, 4, 3)), M_PI * 16, 1e-6);
    CHECK_NEAR(volume(cone(3, 3, 4)), M_PI * 36, 1e-6);
    CHECK_NEAR(volume(sphere(3)), M_PI * 36, 1e-6);
    CHECK_BOUNDS(sphere(3), -3, -3, -3, 3, 3, 3);
    CHECK_NEAR(volume(torus(10, 2)), 2 * M_PI * M_PI * 10 * 4, 1e-6);
    CHECK_BOUNDS(torus(10, 2), -12, -12, -2, 12, 12, 2);
}

CAD_TEST(holes_reach_a_hair_above_the_face) {
    CHECK_NEAR(volume(hole(4, 10)), M_PI * 4 * 10.01, 1e-6);
    CHECK_BOUNDS(hole(4, 10), -2, -2, -10, 2, 2, 0.01);
    CHECK_NEAR(volume(counterbore(3, 10, 6, 3)), M_PI * 2.25 * 10.01 + M_PI * (9 - 2.25) * 3.01, 1e-6);
    CHECK_BOUNDS(counterbore(3, 10, 6, 3), -3, -3, -10, 3, 3, 0.01);
    double cone = M_PI * 1.51 / 3 * (2.25 + 1.5 * 3.01 + 3.01 * 3.01);
    CHECK_NEAR(volume(countersink(3, 10, 6)), cone + M_PI * 2.25 * 8.5, 1e-6);
    CHECK_BOUNDS(countersink(3, 10, 6), -3.01, -3.01, -10, 3.01, 3.01, 0.01);
    CHECK_NEAR(volume(countersink(3, 1.5, 6)), cone, 1e-6); // only the sink
    // Cut from a face at its own height, a hole leaves no skin.
    Shape plate = cut(box(20, 20, 5), move(countersink(3, 5, 6), 0, 0, 5));
    CHECK_NEAR(volume(plate), 2000 - M_PI * 1.5 / 3 * (2.25 + 4.5 + 9) - M_PI * 2.25 * 3.5, 1e-6);
    CHECK_INT(faces_count(faces(plate)), 8);
    CHECK(!contains(plate, V(0, 0, 4.9999)));
}

CAD_TEST(join_cut_common) {
    Shape a = box(10, 10, 10), b = move(box(10, 10, 10), 5, 0, 0);
    Shape one = join(a, b);
    CHECK_NEAR(volume(one), 1500, 1e-6);
    CHECK_INT(bodies(one), 1);
    CHECK_INT(faces_count(faces(one)), 6); // faces in one plane become one
    CHECK_INT(bodies(join(a, move(a, 30, 0, 0))), 2);
    CHECK_NEAR(volume(join(a)), 1000, 1e-9);
    CHECK_NEAR(volume(join(a, a)), 1000, 1e-6);

    Shape s = {};
    CHECK_INT(volume(s), 0);
    CHECK_INT(bodies(s), 0);
    for (int i = 0; i < 4; i++) s = join(s, move(box(10, 10, 10), i * 10, 0, 0));
    CHECK_NEAR(volume(s), 4000, 1e-6);
    CHECK_INT(bodies(s), 1);
    Shape empty = {};
    CHECK_INT(join(empty, empty).id, 0);
    CHECK_INT(move(empty, 1, 2, 3).id, 0);
    CHECK_INT(turn_z(empty, 90).id, 0);
    CHECK_INT(mirror(empty, V(0, 0, 0), X_AXIS).id, 0);
    CHECK_INT(scale(empty, 2).id, 0);
    CHECK_INT(centered(empty).id, 0);
    CHECK_INT(grid(empty, 2, 2, 3, 3).id, 0);

    CHECK_NEAR(volume(common(a, b)), 500, 1e-6);
    CHECK_INT(common(a, move(a, 50, 0, 0)).id, 0);
    CHECK_INT(common(a, empty).id, 0);
    CHECK_NEAR(volume(cut(a, b)), 500, 1e-6);
    CHECK_NEAR(volume(cut(a, empty)), 1000, 1e-9);
    CHECK_INT(cut(a, box(20, 20, 20)).id, 0); // nothing left
    CHECK_NEAR(volume(cut(a, b, move(a, -5, 0, 0))), 0, 1e-9);

    Shape many[10];
    for (int i = 0; i < 10; i++) many[i] = move(box(2, 2, 2), i * 1.5, 0, 0);
    Shape bar = join_all(many, 10);
    CHECK_NEAR(volume(bar), (13.5 + 2) * 4, 1e-6);
    CHECK_INT(bodies(bar), 1);
    CHECK_INT(join_all(many, 0).id, 0);
    CHECK_INT(join_all(nullptr, 0).id, 0);
    Shape holes[3];
    for (int i = 0; i < 3; i++) holes[i] = move(hole(2, 5), -5 + 5 * i, 0, 5);
    CHECK_NEAR(volume(cut_all(box(20, 4, 5), holes, 3)), 400 - 3 * M_PI * 5, 1e-6);
    CHECK_NEAR(volume(cut_all(box(20, 4, 5), nullptr, 0)), 400, 1e-9);
}

CAD_TEST(half_keeps_the_side_shown) {
    Shape box = box(10, 10, 10);
    Shape top = half(box, V(0, 0, 5), Z_AXIS);
    CHECK_NEAR(volume(top), 500, 1e-6);
    CHECK_BOUNDS(top, -5, -5, 5, 5, 5, 10);
    CHECK_BOUNDS(half(box, V(2, 0, 0), V(-1, 0, 0)), -5, -5, 0, 2, 5, 10);
    CHECK_NEAR(area(half(rect(10, 10), V(0, 0, 0), X_AXIS)), 50, 1e-6);
    Shape none = {};
    CHECK_INT(half(none, V(0, 0, 0), X_AXIS).id, 0);
}

CAD_TEST(places) {
    Shape cube = box(2, 2, 2);
    CHECK_BOUNDS(move(cube, 1, 2, 3), 0, 1, 3, 2, 3, 5);
    CHECK_BOUNDS(cube, -1, -1, 0, 1, 1, 2); // the original stays
    CHECK_BOUNDS(turn_x(move(cube, 0, 10, 0), 90), -1, -2, 9, 1, 0, 11);
    CHECK_BOUNDS(turn_y(move(cube, 0, 0, 10), 90), 10, -1, -1, 12, 1, 1);
    CHECK_BOUNDS(turn_z(move(cube, 10, 0, 0), 90), -1, 9, 0, 1, 11, 2);
    CHECK_BOUNDS(turn(move(cube, 10, 0, 0), V(5, 0, 0), Z_AXIS, 180), -1, -1, 0, 1, 1, 2);
    CHECK_BOUNDS(mirror(move(cube, 10, 0, 0), V(0, 0, 0), X_AXIS), -11, -1, 0, -9, 1, 2);
    CHECK_BOUNDS(mirror(cube, V(0, 0, 5), V(0, 0, -3)), -1, -1, 8, 1, 1, 10);
    CHECK_NEAR(volume(mirror(cube, V(3, 0, 0), V(1, 1, 0))), 8, 1e-9);
    CHECK_BOUNDS(scale(move(cube, 10, 0, 0), 2), 18, -2, 0, 22, 2, 4);
    CHECK_NEAR(volume(scale(cylinder(1, 1), 3)), 27 * M_PI, 1e-6);
    CHECK_BOUNDS(centered(move(box(2, 2, 10), 7, 8, 9)), -1, -1, -5, 1, 1, 5);
    CHECK_BOUNDS(on_bed(sphere(3)), -3, -3, 0, 3, 3, 6);
    Shape mirrored = mirror(cube, V(5, 0, 0), X_AXIS); // a mirrored shape works on like any other
    CHECK_NEAR(volume(join(cube, mirrored)), 16, 1e-6);
    CHECK_NEAR(volume(cut(box(30, 3, 3), mirrored)), 270 - 8, 1e-6);
}

CAD_TEST(copies) {
    Shape g = grid(box(2, 2, 2), 3, 2, 5, 5);
    CHECK_INT(bodies(g), 6);
    CHECK_NEAR(volume(g), 48, 1e-6);
    CHECK_BOUNDS(g, -6, -3.5, 0, 6, 3.5, 2);
    CHECK_INT(bodies(grid(box(2, 2, 2), 3, 1, 2, 0)), 1); // touching copies are joined
    CHECK_NEAR(volume(grid(box(2, 2, 2), 3, 1, 1, 0)), 16, 1e-6);
    CHECK_BOUNDS(grid(move(box(2, 2, 2), 10, 0, 0), 1, 1, 0, 0), 9, -1, 0, 11, 1, 2);
    Shape r = ring(move(box(2, 2, 2), 10, 0, 0), 4);
    CHECK_INT(bodies(r), 4);
    CHECK_NEAR(volume(r), 32, 1e-6);
    CHECK_BOUNDS(r, -11, -11, 0, 11, 11, 2);
    CHECK_INT(bodies(ring(move(box(2, 2, 2), 10, 0, 0), 40)), 1);
    CHECK_NEAR(volume(cut(box(20, 20, 2), grid(cylinder(1, 2), 2, 2, 10, 10))), 800 - 8 * M_PI, 1e-6);
}

CAD_TEST(flat_shapes) {
    CHECK_NEAR(area(rect(4, 6)), 24, 1e-9);
    CHECK_BOUNDS(rect(4, 6), -2, -3, 0, 2, 3, 0);
    CHECK_INT(volume(rect(4, 6)), 0);
    CHECK_INT(bodies(rect(4, 6)), 0);
    CHECK_NEAR(area(rounded_rect(10, 6, 1)), 60 - (4 - M_PI), 1e-6);
    CHECK_NEAR(area(rounded_rect(10, 6, 3)), 60 - (4 - M_PI) * 9, 1e-6);
    CHECK_NEAR(area(rounded_rect(10, 6, 0)), 60, 1e-9);
    CHECK_NEAR(area(circle(3)), 9 * M_PI, 1e-6);
    CHECK_INT(edges_count(edges_round(edges(extrude(circle(3), 1)), 3)), 2);
    CHECK_NEAR(area(ellipse(2, 5)), 10 * M_PI, 1e-6);
    CHECK_BOUNDS(ellipse(2, 5), -2, -5, 0, 2, 5, 0);
    CHECK_BOUNDS(ellipse(5, 2), -5, -2, 0, 5, 2, 0);
    CHECK_NEAR(area(slot(10, 4)), 24 + 4 * M_PI, 1e-6);
    CHECK_BOUNDS(slot(10, 4), -5, -2, 0, 5, 2, 0);
    CHECK_NEAR(area(slot(4, 4)), 4 * M_PI, 1e-6);
    CHECK_NEAR(area(ngon(6, 10)), 150 * sqrt(3), 1e-6);
    CHECK_BOUNDS(ngon(6, 10), -10, -5 * sqrt(3), 0, 10, 5 * sqrt(3), 0);
    CHECK_BOUNDS(ngon(3, 2), -1, -sqrt(3), 0, 2, sqrt(3), 0);

    CHECK_NEAR(area(polygon(V(0, 0), V(10, 0), V(0, 5))), 25, 1e-9);
    CHECK_NEAR(area(polygon(V(0, 0), V(10, 0), V(10, 0), V(10, 10), V(0, 10), V(0, 0))), 100, 1e-9);
    Shape arrow = polygon(V(0, 0), V(10, 5), V(0, 10), V(3, 5)); // not convex
    CHECK_NEAR(area(arrow), 35, 1e-9);
    // Whichever way round the corners go, a level shape extrudes upward.
    CHECK_BOUNDS(extrude(polygon(V(0, 0), V(0, 5), V(10, 0)), 2), 0, 0, 0, 10, 5, 2);
    CHECK_BOUNDS(extrude(polygon(V(0, 0), V(10, 0), V(0, 5)), 2), 0, 0, 0, 10, 5, 2);
    // Upright ones go where stand_xz() and stand_yz() would.
    CHECK_BOUNDS(extrude(polygon(V(0, 0, 0), V(10, 0, 0), V(10, 0, 10)), 2), 0, -2, 0, 10, 0, 10);
    CHECK_BOUNDS(extrude(polygon(V(0, 0, 0), V(10, 0, 10), V(10, 0, 0)), 2), 0, -2, 0, 10, 0, 10);
    CHECK_BOUNDS(extrude(polygon(V(0, 0, 0), V(0, 10, 0), V(0, 10, 10)), 2), 0, 0, 0, 2, 10, 10);
    CHECK_BOUNDS(extrude(polygon(V(0, 0, 0), V(0, 10, 10), V(0, 10, 0)), 2), 0, 0, 0, 2, 10, 10);

    Shape plate = cut(rect(20, 10), circle(2), move(circle(2), 6, 0, 0));
    CHECK_NEAR(area(plate), 200 - 8 * M_PI, 1e-6);
    CHECK_NEAR(volume(extrude(plate, 3)), (200 - 8 * M_PI) * 3, 1e-6);
    CHECK_NEAR(area(join(rect(10, 10), move(rect(10, 10), 5, 0, 0))), 150, 1e-6);
    CHECK_NEAR(area(common(rect(10, 10), move(rect(10, 10), 5, 0, 0))), 50, 1e-6);
    CHECK_BOUNDS(extrude(common(rect(10, 10), move(rect(10, 10), 5, 0, 0)), 1), 0, -5, 0, 5, 5, 1);
    CHECK_NEAR(volume(extrude(grid(circle(1), 3, 3, 5, 5), 2)), 18 * M_PI, 1e-6);
}

CAD_TEST(words) {
    Shape hi = text("Hi", 10, nullptr);
    Bounds b = bounds(hi);
    CHECK_NEAR(b.middle.x, 0, 1e-6);
    CHECK_NEAR(b.middle.y, 0, 1e-6);
    CHECK(b.size.y > 5 && b.size.y < 11);
    CHECK(area(hi) > 5);
    Shape raised = extrude(hi, 1);
    CHECK(volume(raised) > 5);
    CHECK_BOUNDS(raised, b.min.x, b.min.y, 0, b.max.x, b.max.y, 1);
    Shape sunk = cut(box(30, 20, 3), move(extrude(hi, 1), 0, 0, 2));
    CHECK_NEAR(volume(sunk), 1800 - volume(raised), 1e-3);
}

CAD_TEST(flat_shapes_grown_and_stood_up) {
    CHECK_NEAR(area(grow(rect(10, 10), 1)), 140 + M_PI, 1e-6);
    CHECK_NEAR(area(grow(rect(10, 10), -1)), 64, 1e-6);
    CHECK_NEAR(area(grow(rect(10, 10), 0)), 100, 1e-9);
    CHECK_NEAR(volume(grow(box(10, 10, 10), -1)), 512, 1e-4);
    CHECK_NEAR(volume(grow(box(10, 10, 10), 1)), 1600 + 30 * M_PI + 4 * M_PI / 3, 1e-4);
    Shape none = {};
    CHECK_INT(grow(none, 1).id, 0);
    CHECK_NEAR(area(round_corners(rect(10, 10), 2)), 100 - (4 - M_PI) * 4, 1e-6);

    CHECK_BOUNDS(stand_xz(rect(4, 6)), -2, 0, -3, 2, 0, 3);
    CHECK_BOUNDS(extrude(stand_xz(rect(4, 6)), 5), -2, -5, -3, 2, 0, 3);
    CHECK_BOUNDS(stand_yz(rect(4, 6)), 0, -2, -3, 0, 2, 3);
    CHECK_BOUNDS(extrude(stand_yz(rect(4, 6)), 5), 0, -2, -3, 5, 2, 3);
}

CAD_TEST(mirrored_flat_shapes_extrude_the_mirrored_way) {
    Shape tab = move(rect(4, 2), 10, 0, 0);
    CHECK_BOUNDS(extrude(mirror(tab, V(0, 0, 0), X_AXIS), 3), -12, -1, 0, -8, 1, 3);
    CHECK_BOUNDS(extrude(mirror(tab, V(0, 0, 0), Y_AXIS), 3), 8, -1, 0, 12, 1, 3);
    CHECK_BOUNDS(extrude(mirror(tab, V(0, 0, 0), Z_AXIS), 3), 8, -1, -3, 12, 1, 0);
    CHECK_BOUNDS(extrude(mirror(stand_xz(rect(4, 2)), V(0, 0, 0), Y_AXIS), 3), -2, 0, -1, 2, 3, 1);
    CHECK_BOUNDS(extrude(mirror(stand_xz(rect(4, 2)), V(0, 0, 0), X_AXIS), 3), -2, -3, -1, 2, 0, 1);
    Shape ring = cut(circle(3), circle(1));
    Shape both = join(mirror(move(ring, 5, 0, 0), V(0, 0, 0), X_AXIS), move(ring, 5, 0, 0));
    CHECK_NEAR(area(both), 16 * M_PI, 1e-6);
    CHECK_NEAR(volume(extrude(both, 2)), 32 * M_PI, 1e-6);
    CHECK_BOUNDS(extrude(both, 2), -8, -3, 0, 8, 3, 2);
    CHECK_BOUNDS(extrude(grow(tab, 1), 1), 7, -2, 0, 13, 2, 1);
    CHECK_BOUNDS(extrude(grow(stand_xz(rect(4, 2)), -0.5), 1), -1.5, -1, -0.5, 1.5, 0, 0.5);
    CHECK_BOUNDS(extrude(round_corners(stand_xz(rect(4, 2)), 0.5), 1), -2, -1, -1, 2, 0, 1);
    CHECK_BOUNDS(extrude(cut(stand_xz(rect(4, 2)), stand_xz(circle(0.5))), 1), -2, -1, -1, 2, 0, 1);
    CHECK_BOUNDS(extrude(flat_of(faces_facing(faces(box(2, 2, 2)), V(0, 0, -1))), 3), -1, -1, -3, 1, 1, 0);
    CHECK_NEAR(area(flat_of(faces_facing(faces(box(2, 2, 2)), V(0, 0, -1)))), 4, 1e-9);
}

CAD_TEST(paths) {
    Path p = path(V(0, 0));
    line_to(p, V(10, 0));
    line_to(p, V(10, 10));
    line_to(p, V(0, 10));
    CHECK_NEAR(area(fill(p)), 100, 1e-9);
    line_to(p, V(0, 0)); // closed by hand is as good
    CHECK_NEAR(area(fill(p)), 100, 1e-9);
    CHECK_NEAR(volume(extrude(fill(p), 2)), 200, 1e-6);

    Path round = path(V(0, 0));
    line_to(round, V(10, 0));
    arc_to(round, V(15, 5), V(10, 10));
    line_to(round, V(0, 10));
    CHECK_NEAR(area(fill(round)), 100 + M_PI * 25 / 2, 1e-6);

    Path wavy = path(V(0, 0));
    curve_to(wavy, V(3, -4), V(7, -4), V(10, 0));
    smooth_to(wavy, V(12, 5), V(10, 10), V(5, 8), V(0, 10));
    Shape face = fill(wavy);
    CHECK(area(face) > 100 && area(face) < 150);
    CHECK_INT(edges_count(edges(wire(wavy))), 2);
    CHECK_INT(volume(extrude(face, 1)) > 100, 1);

    // The example of the guide's paths, upright: turned about Z into a solid of revolution.
    Path side = path(V(5, 0, 0));
    line_to(side, V(8, 0, 0));
    line_to(side, V(8, 0, 4));
    line_to(side, V(5, 0, 4));
    CHECK_BOUNDS(extrude(fill(side), 1), 5, -1, 0, 8, 0, 4);
    CHECK_NEAR(volume(revolve(fill(side), V(0, 0, 0), Z_AXIS, 360)), M_PI * (64 - 25) * 4, 1e-6);
}

CAD_TEST(flat_to_solid) {
    CHECK_BOUNDS(extrude(rect(4, 4), 5), -2, -2, 0, 2, 2, 5);
    CHECK_BOUNDS(extrude(rect(4, 4), -5), -2, -2, -5, 2, 2, 0);
    double top = 10 - 2 * 5 * tan(10 * M_PI / 180);
    double frustum = 5.0 / 3 * (100 + top * top + 10 * top);
    CHECK_NEAR(volume(extrude_taper(rect(10, 10), 5, 10)), frustum, 1e-4);
    CHECK_BOUNDS(extrude_taper(rect(10, 10), 5, 10), -5, -5, 0, 5, 5, 5);
    CHECK_NEAR(volume(extrude_taper(rect(10, 10), -5, 10)), frustum, 1e-4);
    CHECK_BOUNDS(extrude_taper(rect(10, 10), -5, 10), -5, -5, -5, 5, 5, 0);
    CHECK_NEAR(area(flat_of(faces_on(faces(extrude_taper(rect(10, 10), 5, 10)), V(0, 0, 5), Z_AXIS))), top * top, 1e-4);
    CHECK(volume(extrude_taper(rect(10, 10), 5, -10)) > 500);
    CHECK_NEAR(volume(extrude_taper(rect(10, 10), 5, 0)), 500, 1e-6);

    Shape side = move(stand_xz(rect(2, 4)), 5, 0, 0);
    CHECK_NEAR(volume(revolve(side, V(0, 0, 0), Z_AXIS, 360)), 2 * M_PI * 5 * 8, 1e-6);
    CHECK_NEAR(volume(revolve(side, V(0, 0, 0), Z_AXIS, 180)), M_PI * 40, 1e-6);
    CHECK_BOUNDS(revolve(side, V(0, 0, 0), Z_AXIS, 180), -6, 0, -2, 6, 6, 2);
    CHECK_BOUNDS(revolve(side, V(0, 0, 0), Z_AXIS, -90), 0, -6, -2, 6, 0, 2);
    CHECK_NEAR(volume(revolve(move(rect(2, 4), 5, 0, 0), V(0, 0, 0), Y_AXIS, 360)), 80 * M_PI, 1e-6);
    // Up to the axis: a solid without a hole.
    CHECK_NEAR(volume(revolve(move(stand_xz(rect(2, 4)), 1, 0, 0), V(0, 0, 0), Z_AXIS, 360)), 16 * M_PI, 1e-6);

    CHECK_NEAR(volume(loft(rect(10, 10), move(rect(6, 6), 0, 0, 10))), 10.0 / 3 * (100 + 36 + 60), 1e-4);
    CHECK(volume(loft(rect(10, 10), move(circle(3), 0, 0, 5), move(rect(10, 10), 0, 0, 10))) > 200);

    Path along = path(V(0, 0, 0));
    line_to(along, V(20, 0, 0));
    Shape rod = sweep(stand_yz(circle(1)), wire(along));
    CHECK_NEAR(volume(rod), 20 * M_PI, 1e-4);
    CHECK_BOUNDS(rod, 0, -1, -1, 20, 1, 1);
    Shape pipe = sweep(stand_yz(cut(circle(2), circle(1))), wire(along));
    CHECK_NEAR(volume(pipe), 60 * M_PI, 1e-4);
    line_to(along, V(20, 15, 0));
    CHECK_NEAR(volume(sweep(stand_yz(rect(2, 2)), wire(along))), 4 * 35, 1e-3); // mitred corner
    Shape spring = sweep(move(stand_xz(circle(1)), 10, 0, 0), helix(10, 5, 15));
    // The circle stands in the XZ plane, not square to the climbing line, so what is swept is a little thinner.
    CHECK_NEAR(volume(spring), M_PI * 3 * 2 * M_PI * 10, 0.1);
    CHECK_BOUNDS(helix(10, 5, 15), -10, -10, 0, 10, 10, 15);
}

static const char *entered_name;
static int entered_line;
static void on_entered(CadAt at, const char *function) {
    entered_name = function;
    entered_line = at.line;
}

CAD_TEST(every_call_says_where_it_is) {
    cad_entered = on_entered;
    Shape box = box(1, 1, 1);
    CHECK_STR(str_from(entered_name), S("box"));
    CHECK_INT(entered_line, __LINE__ - 2);
    Shape turned = turn_x(box, 10);
    CHECK_STR(str_from(entered_name), S("turn_x"));
    CHECK_INT(volume(turned) > 0, 1);
    CHECK_STR(str_from(entered_name), S("volume"));
    CHECK(faces_count(faces(box)) == 6);
    CHECK_STR(str_from(entered_name), S("faces_count"));
    cad_entered = nullptr;
}

CAD_TEST(knowing) {
    Shape a = box(10, 10, 10);
    CHECK_NEAR(distance(a, move(a, 15, 0, 0)), 5, 1e-9);
    CHECK_NEAR(distance(a, move(a, 5, 0, 0)), 0, 1e-9);
    CHECK(contains(a, V(0, 0, 5)));
    CHECK(!contains(a, V(0, 0, 11)));
    Shape none = {};
    CHECK(!contains(none, V(0, 0, 0)));
    CHECK_INT(area(none), 0);
    Shape two = join(a, move(a, 30, 0, 0));
    CHECK_INT(bodies(two), 2);
    CHECK_NEAR(volume(body(two, 0)) + volume(body(two, 1)), 2000, 1e-6);
    Bounds b = bounds(move(a, 1, 2, 3));
    CHECK_NEAR(b.middle.x, 1, 1e-6);
    CHECK_NEAR(b.size.z, 10, 1e-6);
    check(volume(a) > 0, "a box has a volume");
}

CAD_TEST(load_a_step_file) {
    Str folder = temp_dir(cad_arena, "physical-cad-load");
    OccTree tree = {.shape = occ_box((V){0, 0, 0}, (V){1, 2, 3}), .name = "block"};
    REQUIRE(occ_write_step(&tree, str_c(cad_arena, path_join(cad_arena, folder, S("block.step")))));
    cad_folder = str_c(cad_arena, folder);
    Shape loaded = load("block.step");
    CHECK_NEAR(volume(loaded), 6, 1e-6);
    CHECK_BOUNDS(move(loaded, 1, 0, 0), 1, 0, 0, 2, 2, 3);

    FAILS(load(""), "load: no file is named");
    FAILS(load("block.stl"), "load: block.stl is not a STEP file");
    FAILS(load("gone.step"), "load: there is no file ");
    Err err = {};
    REQUIRE(file_write(cad_arena, path_join(cad_arena, folder, S("bad.STP")), S("nothing of the kind"), 0600, &err));
    FAILS(load("bad.STP"), "load: ");
    cad_folder = nullptr;
    CHECK(remove_tree(cad_arena, folder, &err));
}

CAD_TEST(messages_for_sizes) {
    Shape s = {};
    FAILS(box(0, 1, 1), "box: x is 0; it has to be more than 0");
    FAILS(box(1, -2, 1), "box: y is -2; it has to be more than 0");
    FAILS(box(1, 1, NAN), "box: z is nan, not a number; look for a division by zero");
    FAILS(box(INFINITY, 1, 1), "box: x is inf, not a number");
    FAILS(box(1e9, 1, 1), "box: x is 1e+09, which is out of range");
    FAILS(box(1e-7, 1, 1), "box: x is 1e-07 mm, too small to make");
    FAILS(block(V(0, 0, 0), V(1, 0, 1)),
          "block: the corners (0, 0, 0) and (1, 0, 1) share y, so the box would be flat");
    FAILS(block(V(0, 0, NAN), V(1, 1, 1)), "block: a corner is nan");
    FAILS(rounded_box(10, 20, 5, 6), "rounded_box: r is 6, but 10 x 20 has room for 5 at most");
    FAILS(rounded_box(10, 20, 5, -1), "rounded_box: r is -1; a corner radius is 0 or more");
    FAILS(cylinder(0, 1), "cylinder: r is 0");
    FAILS(tube(3, 3, 1), "tube: r_inside (3) has to be smaller than r_outside (3)");
    FAILS(cone(-1, 1, 1), "cone: a radius cannot be negative");
    FAILS(cone(0, 0, 1), "cone: both radii are 0");
    FAILS(sphere(-1), "sphere: r is -1");
    FAILS(torus(2, 2), "torus: r_tube (2) has to be smaller than r_ring (2)");
    FAILS(hole(0, 1), "hole: d is 0");
    FAILS(counterbore(6, 10, 5, 2), "counterbore: head_d (5) has to be larger than the hole's d (6)");
    FAILS(counterbore(3, 2, 6, 2), "counterbore: head_depth (2) has to be less than the whole depth (2)");
    FAILS(countersink(6, 10, 6), "countersink: head_d (6) has to be larger");
    FAILS(countersink(3, 1, 6), "countersink: a head of 6 on a 3 hole is 1.5 deep, more than the depth 1");
    FAILS(rect(1, 0), "rect: y is 0");
    FAILS(circle(NAN), "circle: r is nan");
    FAILS(ellipse(1, -1), "ellipse: ry is -1");
    FAILS(slot(3, 4), "slot: length (3) includes the round ends, so it cannot be less than width (4)");
    FAILS(ngon(2, 1), "ngon: 2 sides; from 3 to 1000");
    FAILS(helix(1, 0, 1), "helix: pitch is 0");
    FAILS(helix(1, 0.001, 100), "turns are more than 1000");
    FAILS(move(box(1, 1, 1), NAN, 0, 0), "move: the way is nan");
    FAILS(turn_z(box(1, 1, 1), INFINITY), "turn_z: degrees is inf");
    FAILS(turn(box(1, 1, 1), V(0, 0, 0), V(0, 0, 0), 90), "turn: axis is (0, 0, 0), which is no direction");
    FAILS(mirror(box(1, 1, 1), V(0, 0, 0), V(0, 0, 0)), "mirror: normal is (0, 0, 0)");
    FAILS(half(box(1, 1, 1), V(0, 0, 0), V(0, 0, 0)), "half: toward is (0, 0, 0)");
    FAILS(scale(box(1, 1, 1), -1), "scale: factor is -1; it has to be more than 0 (mirror() makes a mirror image)");
    FAILS(scale(box(1, 1, 1), 1e5), "scale: a factor of 100000");
    FAILS(grid(box(1, 1, 1), 0, 1, 1, 1), "grid: 0 by 1 copies; both counts have to be at least 1");
    FAILS(grid(box(1, 1, 1), 100, 100, 2, 2), "grid: 100 by 100 copies is more than 2000");
    FAILS(grid(box(1, 1, 1), 2, 1, 0, 0), "grid: the step is 0");
    FAILS(ring(box(1, 1, 1), 0), "ring: 0 copies");
    FAILS(volume((Shape){1234}), "volume: this is not a shape");
    FAILS(volume((Shape){-1}), "volume: this is not a shape");
    FAILS(bounds(s), "bounds: the shape is empty");
    FAILS(distance(s, box(1, 1, 1)), "distance: one of the shapes is empty");
    FAILS(contains(rect(1, 1), V(0, 0, 0)), "contains: only a solid has an inside");
    FAILS(body(box(1, 1, 1), 1), "body: there is no body 1; the shape has 1, counted from 0");
    FAILS(body(s, 0), "body: there is no body 0; the shape has 0");
    FAILS(check(false, "the wall is %.1f mm", 0.5), "the wall is 0.5 mm");
    CHECK_INT(failed_line, __LINE__ - 1);
}

CAD_TEST(messages_for_shapes_of_the_wrong_kind) {
    Shape solid = box(10, 10, 10), flat = rect(5, 5), none = {};
    Path p = path(V(0, 0, 0));
    line_to(p, V(10, 0, 0));
    Shape line = wire(p);
    FAILS(join(solid, flat), "join: shape 2 is flat but the others are solid; extrude() the flat one first");
    FAILS(join(flat, solid), "join: shape 2 is solid but the others are flat");
    FAILS(join(solid, line), "join: shape 2 is only a line");
    FAILS(join_all(&solid, -1), "join_all: count is -1");
    FAILS(join_all(nullptr, 2), "join_all: the array of shapes is null");
    FAILS(cut(none, solid), "cut: the shape to cut from (the first one) is empty");
    FAILS(cut(line, solid), "cut: the shape to cut from is only a line");
    FAILS(cut(solid, flat), "cut: shape 2 is flat but the others are solid");
    FAILS(cut(flat, solid), "cut: shape 2 is solid but the others are flat");
    FAILS(common(solid, flat), "common: one shape is solid and the other flat");
    FAILS(common(solid, line), "common: a line");
    FAILS(extrude(solid, 1), "extrude: this is a solid, not a flat shape");
    FAILS(extrude(line, 1), "extrude: this is only a line; fill() the path");
    FAILS(extrude(none, 1), "extrude: the flat shape is empty");
    FAILS(extrude(flat, 0), "extrude: the height is 0, so there would be no solid");
    FAILS(extrude(join(flat, move(stand_xz(rect(5, 5)), 20, 0, 0)), 1), "planes turned against each other");
    FAILS(extrude_taper(flat, 1, 90), "extrude_taper: degrees is 90");
    FAILS(extrude_taper(flat, 100, 30), "extrude_taper: ");
    FAILS(revolve(flat, V(0, 0, 0), Z_AXIS, 360), "revolve: the axis is square to the flat shape");
    FAILS(revolve(flat, V(0, 0, 0), Y_AXIS, 360), "revolve: the flat shape lies on both sides of the axis");
    FAILS(revolve(flat, V(9, 0, 0), Y_AXIS, 0), "revolve: degrees is 0");
    FAILS(revolve(flat, V(9, 0, 0), Y_AXIS, 400), "revolve: degrees is 400");
    FAILS(revolve(solid, V(9, 0, 0), Y_AXIS, 90), "revolve: this is a solid");
    FAILS(loft(flat), "loft: needs at least two flat shapes");
    FAILS(loft(flat, solid), "loft: this is a solid");
    FAILS(loft(grid(circle(1), 2, 1, 5, 0), flat), "loft: shape 1 is 2 separate flat shapes; it takes one outline");
    FAILS(loft(flat, flat), "loft: ");
    FAILS(sweep(flat, solid), "sweep: the second shape has to be a line: wire(path) or helix()");
    FAILS(sweep(flat, line), "sweep: the flat shape must stand across the start of the line");
    FAILS(sweep(solid, line), "sweep: this is a solid");
    FAILS(grow(line, 1), "grow: a line has no sides to move");
    FAILS(grow(flat, -3), "grow: shrinking by 3 mm leaves nothing");
    FAILS(grow(solid, -6), "grow: could not shrink by 6 mm");
    FAILS(round_corners(solid, 1), "round_corners: this is a solid");
    FAILS(round_corners(flat, 4), "round_corners: 4 mm is too much for these corners (the shortest side is 5 mm)");
    FAILS(stand_xz(solid), "stand_xz: this stands up flat shapes; turn a solid with turn_x()");
    FAILS(stand_yz(solid), "stand_yz: this stands up flat shapes");
    FAILS(text("", 5, nullptr), "text: there is nothing to write");
    FAILS(text("  ", 5, nullptr), "text: there is nothing to write");
    FAILS(text(nullptr, 5, nullptr), "text: there is nothing to write");
    FAILS(text("\xff", 5, nullptr), "text: the words are not valid UTF-8");
    FAILS(text("a", 0, nullptr), "text: size is 0");
    FAILS(text("a", 5, "no-such-font.ttf"), "text: there is no font file ./no-such-font.ttf");
}

CAD_TEST(messages_for_outlines_and_paths) {
    FAILS(polygon(V(0, 0), V(1, 0)), "polygon: needs at least 3 different corners, and has 2");
    FAILS(polygon(V(0, 0), V(1, 0), V(1, 0), V(0, 0)), "and has 2");
    FAILS(polygon(V(0, 0), V(1, 1), V(2, 2)), "polygon: all the corners are in one line");
    FAILS(polygon(V(0, 0, 0), V(1, 0, 0), V(1, 1, 0), V(0, 1, 1)), "polygon: the corners are not all in one plane");
    FAILS(
        polygon(V(0, 0), V(10, 10), V(10, 0), V(0, 10)),
        "polygon: the outline crosses or touches itself: the side from (0, 0, 0) to (10, 10, 0) meets the side from (10, 0, 0) to (0, 10, 0)");
    FAILS(polygon(V(0, 0), V(10, 0), V(5, 0), V(5, 5)), "polygon: the outline crosses or touches itself");
    FAILS(polygon(V(0, 0), V(10, 0), V(10, 10), V(5, 0), V(0, 10)), "polygon: the outline crosses or touches itself");
    FAILS(polygon(V(0, 0), V(NAN, 0), V(1, 1)), "polygon: a corner is nan");

    Path never = {};
    FAILS(line_to(never, V(1, 0)), "line_to: this path was never started; use path(start)");
    FAILS(fill(never), "fill: this path was never started");
    FAILS(wire((Path){99}), "wire: this path was never started");
    Path p = path(V(0, 0));
    FAILS(fill(p), "fill: the path has only its start");
    FAILS(wire(p), "wire: the path has only its start");
    FAILS(line_to(p, V(0, 0)), "line_to: the path is already at (0, 0, 0)");
    FAILS(arc_to(p, V(1, 1), V(0, 0)), "arc_to: the arc ends where it starts; circle() makes a whole circle");
    FAILS(arc_to(p, V(1, 1), V(2, 2)), "arc_to: the three points are in a straight line");
    FAILS(arc_to(p, V(0, 0), V(2, 0)), "arc_to: the path is already at");
    FAILS(curve_to(p, V(0, 0), V(0, 0), V(0, 0)), "curve_to: all the points are where the path already is");
    FAILS(smooth_to(p, V(1, 1), V(1, 1)), "smooth_to: the path is already at (1, 1, 0)");
    line_to(p, V(10, 0));
    FAILS(fill(p), "fill: the path is one straight line, so there is nothing inside it");
    line_to(p, V(0, 10));
    line_to(p, V(10, 10));
    FAILS(fill(p), "fill: there is no flat shape inside this path: it crosses or touches itself");
    Path q = path(V(0, 0, 0));
    line_to(q, V(10, 0, 0));
    line_to(q, V(10, 10, 0));
    line_to(q, V(0, 10, 5));
    FAILS(fill(q), "fill: the path does not lie in one plane");
}

TEST_MAIN
