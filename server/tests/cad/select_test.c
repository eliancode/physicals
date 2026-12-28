// Choosing edges and faces, and rounding, chamfering and hollowing what was chosen.
#include "_cad.h"

CAD_TEST(choosing_edges) {
    Shape box = box(20, 10, 5);
    Edges all = edges(box);
    CHECK_INT(edges_count(all), 12);
    CHECK_INT(edges_count(edges_along(all, X_AXIS)), 4);
    CHECK_INT(edges_count(edges_along(all, V(0, 0, -3))), 4);
    CHECK_INT(edges_count(edges_along(all, V(1, 1, 0))), 0);
    Edges top = edges_on(all, V(0, 0, 5), Z_AXIS);
    CHECK_INT(edges_count(top), 4);
    CHECK_INT(edges_count(edges_on(all, V(10, 0, 0), X_AXIS)), 4);
    CHECK_INT(edges_count(edges_inside(all, V(-11, -6, -1), V(11, 6, 1))), 4);
    CHECK_INT(edges_count(edges_inside(all, V(11, 6, 6), V(9, -6, -1))), 4); // corners either way round
    CHECK_INT(edges_count(edges_near(all, V(10, 5, 2))), 1);
    CHECK_INT(edges_count(edges_along(edges_near(all, V(10, 5, 2)), Z_AXIS)), 1);
    CHECK_INT(edges_count(edges_along(edges_near(all, V(0, -7, 5)), X_AXIS)), 1);
    CHECK_INT(edges_count(edges_round(all, 0)), 0);

    Edges upright = edges_along(all, Z_AXIS);
    CHECK_INT(edges_count(edges_plus(upright, top)), 8);
    CHECK_INT(edges_count(edges_plus(upright, upright)), 4);
    CHECK_INT(edges_count(edges_minus(all, upright)), 8);
    CHECK_INT(edges_count(edges_minus(upright, upright)), 0);
    Edges gathered = {};
    CHECK_INT(edges_count(gathered), 0);
    for (int i = -1; i <= 1; i += 2) gathered = edges_plus(gathered, edges_near(all, V(i * 10, 5, 2)));
    CHECK_INT(edges_count(gathered), 2);
    CHECK_INT(edges_count(edges_minus(gathered, (Edges){0})), 2);

    Shape drilled = cut(box(20, 10, 5), move(cylinder(2, 5), -4, 0, 0), move(cylinder(3, 5), 5, 0, 0));
    CHECK_INT(edges_count(edges_round(edges(drilled), 2)), 2);
    CHECK_INT(edges_count(edges_round(edges(drilled), 3)), 2);
    CHECK_INT(edges_count(edges_round(edges(drilled), 0)), 4);
    CHECK_INT(edges_count(edges_round(edges(drilled), 2.5)), 0);
    CHECK_INT(edges_count(edges_near(edges_round(edges(drilled), 0), V(8, 0, 5))), 1);
    CHECK_INT(edges_count(edges_round(edges_near(edges_round(edges(drilled), 0), V(8, 0, 5)), 3)), 1);
}

CAD_TEST(choosing_faces) {
    Shape box = box(20, 10, 5);
    Faces all = faces(box);
    CHECK_INT(faces_count(all), 6);
    CHECK_INT(faces_count(faces_facing(all, Z_AXIS)), 1);
    CHECK_INT(faces_count(faces_facing(all, V(-2, 0, 0))), 1);
    CHECK_INT(faces_count(faces_facing(all, V(1, 1, 0))), 0);
    CHECK_INT(faces_count(faces_on(all, V(0, 0, 5), Z_AXIS)), 1);
    CHECK_INT(faces_count(faces_on(all, V(3, 3, 0), V(0, 0, -1))), 1);
    CHECK_INT(faces_count(faces_on(all, V(0, 0, 2), Z_AXIS)), 0);
    CHECK_INT(faces_count(faces_plus(faces_facing(all, Z_AXIS), faces_facing(all, X_AXIS))), 2);
    CHECK_INT(faces_count(faces_plus((Faces){0}, faces_facing(all, X_AXIS))), 1);
    CHECK_INT(faces_count(faces_near(all, V(0, 0, 9))), 1);
    CHECK_NEAR(area(flat_of(faces_near(all, V(0, 0, 9)))), 200, 1e-9);
    CHECK_NEAR(area(flat_of(faces_near(all, V(30, 0, 2)))), 50, 1e-9);
    CHECK_INT(edges_count(edges_of(faces_facing(all, Z_AXIS))), 4);
    CHECK_INT(edges_count(edges_of(faces_plus(faces_facing(all, Z_AXIS), faces_facing(all, X_AXIS)))), 7);
    CHECK_INT(edges_count(edges_of((Faces){0})), 0);
    Shape lip = extrude(flat_of(faces_facing(all, X_AXIS)), 2); // from a face, outward
    CHECK_BOUNDS(lip, 10, -5, 0, 12, 5, 5);
    CHECK_BOUNDS(extrude(flat_of(faces_facing(all, V(0, -1, 0))), 2), -10, -7, 0, 10, -5, 5);
}

CAD_TEST(fillet_and_chamfer) {
    Shape box = box(20, 10, 5);
    Shape soft = fillet(box, edges_along(edges(box), Z_AXIS), 2);
    CHECK_NEAR(volume(soft), 1000 - (4 - M_PI) * 4 * 5, 1e-4);
    CHECK_NEAR(volume(box), 1000, 1e-9);
    Shape cut_off = chamfer(box, edges_along(edges(box), Z_AXIS), 2);
    CHECK_NEAR(volume(cut_off), 1000 - 4 * 2 * 5, 1e-4);
    CHECK(volume(fillet(box, edges(box), 1)) < 1000);
    // Edges taken before a cut are still those of the shape as long as they are in it.
    Edges upright = edges_along(edges(box), Z_AXIS);
    Shape drilled = cut(box, move(cylinder(2, 5), 0, 0, 0));
    CHECK_NEAR(volume(fillet(drilled, upright, 2)), 1000 - M_PI * 4 * 5 - (4 - M_PI) * 4 * 5, 1e-3);
    Shape two = join(box, move(box, 40, 0, 0));
    CHECK_NEAR(volume(fillet(two, edges_along(edges(two), Z_AXIS), 2)), 2 * (1000 - (4 - M_PI) * 4 * 5), 1e-3);
}

CAD_TEST(hollowing) {
    Shape box = box(20, 20, 10);
    Shape tray = hollow(box, faces_facing(faces(box), Z_AXIS), 2);
    CHECK_NEAR(volume(tray), 4000 - 16 * 16 * 8, 1e-3);
    CHECK_BOUNDS(tray, -10, -10, 0, 10, 10, 10);
    Shape duct = hollow(box, faces_plus(faces_facing(faces(box), Z_AXIS), faces_facing(faces(box), V(0, 0, -1))), 1);
    CHECK_NEAR(volume(duct), 4000 - 18 * 18 * 10, 1e-3);
    Shape can = cylinder(10, 20);
    CHECK_NEAR(volume(hollow(can, faces_facing(faces(can), Z_AXIS), 1)), M_PI * (100 * 20 - 81 * 19), 1e-2);
}

CAD_TEST(nothing_chosen_says_what_there_is) {
    Shape box = box(20, 10, 5);
    Edges none = edges_along(edges(box), V(1, 1, 0));
    const int before = __LINE__;
    FAILS(fillet(box, none, 1),
          "fillet: no edge was chosen. The shape has 12 edges: 4 straight along X, 4 along Y, 4 along Z");
    CHECK(failed_line > before && failed_line < __LINE__); // the line of the call, for the person
    FAILS(chamfer(box, (Edges){0}, 1), "chamfer: no edge was chosen");
    Shape drilled = cut(box, move(cylinder(2, 5), -4, 0, 0));
    FAILS(fillet(drilled, edges_round(edges(drilled), 3), 1), "circles or arcs of radius 2");
    FAILS(hollow(box, faces_facing(faces(box), V(1, 1, 0)), 1),
          "hollow: no face was chosen to leave open. The shape has 6 faces: flat ones facing +X (1), -X (1), +Y (1)");
    FAILS(flat_of(faces_facing(faces(drilled), V(1, 1, 0))), "1 cylinders of radius 2");
    FAILS(flat_of((Faces){0}), "flat_of: no face was chosen");
}

CAD_TEST(messages) {
    Shape box = box(20, 10, 5), other = move(box, 5, 0, 0), none = {};
    Shape pair = group("pair", box, other);
    Edges upright = edges_along(edges(box), Z_AXIS);
    FAILS(edges(none), "edges: the shape is empty");
    FAILS(faces(none), "faces: the shape is empty");
    FAILS(edges(pair), "edges: this is a group of parts; choose edges on each part before group()");
    FAILS(faces(pair), "faces: this is a group of parts");
    FAILS(fillet(pair, upright, 1), "fillet: this is a group of parts; fillet each part before group()");
    FAILS(fillet(rect(5, 5), upright, 1), "fillet: this is a flat shape; use round_corners()");
    FAILS(chamfer(rect(5, 5), upright, 1), "chamfer: this is a flat shape");
    FAILS(fillet(none, upright, 1), "fillet: only a solid has edges to work on");
    FAILS(fillet(box, upright, 0), "fillet: r is 0; it has to be more than 0");
    FAILS(chamfer(box, upright, -1), "chamfer: size is -1");
    FAILS(fillet(other, upright, 1),
          "fillet: these edges are not of this shape; take edges() from the very shape given to fillet()");
    FAILS(
        fillet(box, upright, 6),
        "fillet: 6 mm is too much for one of these 4 edges; the shortest edge next to them is 10 mm. Use a smaller radius");
    FAILS(chamfer(box, upright, 30), "chamfer: 30 mm is too much for one of these 4 edges");
    FAILS(edges_along(upright, V(0, 0, 0)), "edges_along: direction is (0, 0, 0)");
    FAILS(edges_on(upright, V(0, 0, 0), V(0, 0, 0)), "edges_on: normal is (0, 0, 0)");
    FAILS(edges_inside(upright, V(NAN, 0, 0), V(1, 1, 1)), "edges_inside: min is nan");
    FAILS(edges_round(upright, -1), "edges_round: r is -1");
    FAILS(edges_near(upright, V(INFINITY, 0, 0)), "edges_near: point is inf");
    FAILS(edges_plus(upright, edges(other)), "edges_plus: these were chosen on two different shapes");
    FAILS(edges_minus(upright, edges(other)), "edges_minus: these were chosen on two different shapes");
    FAILS(faces_plus(faces(box), faces(other)), "faces_plus: these were chosen on two different shapes");
    FAILS(edges_count((Edges){77}), "edges_count: this is not a choice of edges or faces");
    FAILS(faces_count((Faces){-3}), "faces_count: this is not a choice");
    FAILS(faces_facing(faces(box), V(0, 0, 0)), "faces_facing: direction is (0, 0, 0)");
    FAILS(flat_of(faces(box)), "flat_of: 6 faces are chosen; narrow it down to one");
    Shape can = cylinder(5, 5);
    FAILS(flat_of(faces_near(faces(can), V(9, 0, 2))), "flat_of: this face is curved");
    FAILS(hollow(box, faces_facing(faces(box), Z_AXIS), 0), "hollow: wall is 0");
    FAILS(hollow(rect(5, 5), faces(box), 1), "hollow: only a solid can be hollowed");
    FAILS(hollow(other, faces_facing(faces(box), Z_AXIS), 1), "hollow: these faces are not of this shape");
    FAILS(hollow(box, faces_facing(faces(box), Z_AXIS), 8),
          "hollow: walls of 8 mm do not work on this shape (20 x 10 x 5)");
}

TEST_MAIN
