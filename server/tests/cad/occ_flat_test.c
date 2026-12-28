// The shim's lines, wires, flat shapes and letters.
#include "cad/occ.h"
#include "test.h"
#include <math.h>

static constexpr double PI = 3.14159265358979323846;

#define NEAR(got, want, tol)                                                                                           \
    do {                                                                                                               \
        double g_ = (got), w_ = (want);                                                                                \
        test_checks++;                                                                                                 \
        if (!(fabs(g_ - w_) <= (tol))) FAILED("%s: got %.10g, want %.10g", #got, g_, w_);                              \
    } while (0)
#define OK(shape)                                                                                                      \
    do {                                                                                                               \
        test_checks++;                                                                                                 \
        if (!(shape)) FAILED("%s failed: %s", #shape, occ_error());                                                    \
    } while (0)
#define REFUSED(call, words)                                                                                           \
    do {                                                                                                               \
        test_checks++;                                                                                                 \
        if (call)                                                                                                      \
            FAILED("%s did not fail", #call);                                                                          \
        else if (!strstr(occ_error(), words))                                                                          \
            FAILED("%s: error \"%s\" lacks \"%s\"", #call, occ_error(), words);                                        \
    } while (0)

static int count(Occ s, OccKind kind) {
    Occ *out;
    return occ_subs(s, kind, &out);
}

static Occ polygon(const V *p, int n) {
    Occ edges[64];
    for (int i = 0; i < n; i++) edges[i] = occ_line(p[i], p[(i + 1) % n]);
    return occ_wire(edges, n);
}

static Occ rect(double x0, double y0, double x1, double y1) {
    V p[4] = {{x0, y0, 0}, {x1, y0, 0}, {x1, y1, 0}, {x0, y1, 0}};
    return occ_face(polygon(p, 4), nullptr, 0);
}

static Occ circle(double cx, double cy, double r) {
    return occ_ellipse_arc((V){cx, cy, 0}, (V){0, 0, 1}, (V){1, 0, 0}, r, r, 0, 360);
}

// The one normal of a flat face.
static V facing(Occ face) {
    OccFace info;
    OccPoint p = {};
    CHECK(occ_face_info(face, &info));
    CHECK(occ_face_at(face, (info.u0 + info.u1) / 2, (info.v0 + info.v1) / 2, &p));
    return p.normal;
}

TEST(lines) {
    Occ line = occ_line((V){0, 0, 0}, (V){3, 4, 0});
    OK(line);
    NEAR(occ_length(line), 5, 1e-12);
    Occ arc = occ_arc((V){1, 0, 0}, (V){0, 1, 0}, (V){-1, 0, 0});
    OK(arc);
    NEAR(occ_length(arc), PI, 1e-9);
    Occ ellipse = occ_ellipse_arc((V){0, 0, 0}, (V){0, 0, 1}, (V){1, 0, 0}, 3, 8, 0, 90);
    OK(ellipse);
    OccEdge info;
    CHECK(occ_edge_info(ellipse, &info));
    CHECK_INT(info.type, OCC_ELLIPSE);
    NEAR(info.start.x, 3, 1e-9);
    NEAR(info.start.y, 0, 1e-9);
    NEAR(info.end.x, 0, 1e-9);
    NEAR(info.end.y, 8, 1e-9);
    Occ wide = occ_ellipse_arc((V){0, 0, 0}, (V){0, 0, 1}, (V){1, 0, 0}, 8, 3, 0, 90);
    CHECK(occ_edge_info(wide, &info));
    NEAR(info.start.x, 8, 1e-9);
    NEAR(info.end.y, 3, 1e-9);
    // From a larger angle to a smaller one walks backwards.
    Occ back = occ_ellipse_arc((V){0, 0, 0}, (V){0, 0, 1}, (V){1, 0, 0}, 5, 5, 90, 0);
    CHECK(occ_edge_info(back, &info));
    NEAR(info.start.y, 5, 1e-9);
    NEAR(info.end.x, 5, 1e-9);
    NEAR(info.length, 5 * PI / 2, 1e-9);
    Occ over = occ_ellipse_arc((V){0, 0, 0}, (V){0, 0, 1}, (V){1, 0, 0}, 5, 5, 270, 450);
    CHECK(occ_edge_info(over, &info));
    NEAR(info.start.y, -5, 1e-9);
    NEAR(info.end.y, 5, 1e-9);
    NEAR(occ_length(circle(0, 0, 2)), 4 * PI, 1e-9);

    V bend[4] = {{0, 0, 0}, {0, 10, 0}, {10, 10, 0}, {10, 0, 0}};
    Occ bezier = occ_bezier(bend, 4);
    OK(bezier);
    CHECK(occ_edge_info(bezier, &info));
    CHECK_INT(info.type, OCC_BEZIER_CURVE);
    NEAR(info.length, 20, 1e-3);
    Occ spline = occ_spline(bend, 4);
    OK(spline);
    CHECK(occ_edge_info(spline, &info));
    CHECK_INT(info.type, OCC_BSPLINE_CURVE);
    NEAR(info.start.x, 0, 1e-9);
    NEAR(info.end.x, 10, 1e-9);
    V loop[5] = {{10, 0, 0}, {0, 10, 0}, {-10, 0, 0}, {0, -10, 0}, {10, 0, 0}};
    Occ round = occ_spline(loop, 5);
    OK(round);
    CHECK(occ_wire_closed(occ_wire(&round, 1)));
    Occ smooth_disc = occ_face(round, nullptr, 0);
    OK(smooth_disc);
    CHECK(occ_area(smooth_disc) > 250 && occ_area(smooth_disc) < 350);

    REFUSED(occ_line((V){1, 1, 1}, (V){1, 1, 1}), "two different points");
    REFUSED(occ_arc((V){0, 0, 0}, (V){1, 0, 0}, (V){2, 0, 0}), "straight line");
    REFUSED(occ_arc((V){0, 0, 0}, (V){0, 0, 0}, (V){2, 0, 0}), "arc");
    REFUSED(occ_ellipse_arc((V){0, 0, 0}, (V){0, 0, 1}, (V){1, 0, 0}, 0, 1, 0, 90), "radius");
    REFUSED(occ_ellipse_arc((V){0, 0, 0}, (V){0, 0, 1}, (V){0, 0, 1}, 1, 1, 0, 90), "x direction");
    REFUSED(occ_ellipse_arc((V){0, 0, 0}, (V){0, 0, 1}, (V){1, 0, 0}, 1, 1, 30, 30), "no length");
    REFUSED(occ_bezier(bend, 1), "2 to 26");
    V same[3] = {{1, 1, 0}, {1, 1, 0}, {2, 2, 0}};
    REFUSED(occ_spline(same, 3), "same");
    REFUSED(occ_bezier(same, 2), "same");
    V bad[2] = {{NAN, 0, 0}, {1, 0, 0}};
    REFUSED(occ_bezier(bad, 2), "number");
}

TEST(wires_and_faces) {
    V p[4] = {{0, 0, 0}, {10, 0, 0}, {10, 6, 0}, {0, 6, 0}};
    Occ edges[4] = {occ_line(p[2], p[3]), occ_line(p[0], p[1]), occ_line(p[3], p[0]), occ_line(p[1], p[2])};
    Occ wire = occ_wire(edges, 4); // in any order
    OK(wire);
    CHECK_INT(occ_kind(wire), OCC_WIRE);
    CHECK(occ_wire_closed(wire));
    CHECK(!occ_wire_closed(occ_wire(edges, 1)));
    CHECK(!occ_wire_closed(occ_wire((Occ[]){edges[1], edges[3]}, 2)));
    REFUSED(occ_wire((Occ[]){edges[0], edges[1]}, 2), "join end to end");
    REFUSED(occ_wire(edges, 0), "no lines");

    Occ face = occ_face(wire, nullptr, 0);
    OK(face);
    NEAR(occ_area(face), 60, 1e-9);
    NEAR(facing(face).z, 1, 1e-12);
    V clockwise[4] = {p[3], p[2], p[1], p[0]};
    Occ face_cw = occ_face(polygon(clockwise, 4), nullptr, 0);
    NEAR(facing(face_cw).z, 1, 1e-12);
    NEAR(occ_area(face_cw), 60, 1e-9);

    Occ hole = circle(3, 3, 1);
    Occ holed = occ_face(wire, &hole, 1);
    OK(holed);
    NEAR(occ_area(holed), 60 - PI, 1e-9);
    CHECK(occ_valid(holed));
    NEAR(facing(holed).z, 1, 1e-12);
    CHECK_INT(count(holed, OCC_WIRE), 2);
    // A hole drawn either way round.
    Occ back = occ_ellipse_arc((V){3, 3, 0}, (V){0, 0, 1}, (V){1, 0, 0}, 1, 1, 360, 0);
    Occ holed_cw = occ_face(wire, &back, 1);
    OK(holed_cw);
    NEAR(occ_area(holed_cw), 60 - PI, 1e-9);
    CHECK(occ_valid(holed_cw));

    // An upright face looks towards a positive axis.
    V up[4] = {{0, 0, 0}, {10, 0, 0}, {10, 0, 6}, {0, 0, 6}};
    NEAR(facing(occ_face(polygon(up, 4), nullptr, 0)).y, 1, 1e-12);
    REFUSED(occ_face(occ_wire(edges, 1), nullptr, 0), "closed");
    V bow[4] = {{0, 0, 0}, {10, 10, 0}, {10, 0, 0}, {0, 10, 0}};
    REFUSED(occ_face(polygon(bow, 4), nullptr, 0), "cross");
    V warped[4] = {{0, 0, 0}, {10, 0, 0}, {10, 10, 5}, {0, 10, 0}};
    REFUSED(occ_face(polygon(warped, 4), nullptr, 0), "one plane");
    Occ outside = circle(30, 3, 1);
    REFUSED(occ_face(wire, &outside, 1), "hole");
    Occ lifted = occ_ellipse_arc((V){3, 3, 1}, (V){0, 0, 1}, (V){1, 0, 0}, 1, 1, 0, 360);
    REFUSED(occ_face(wire, &lifted, 1), "plane");
    REFUSED(occ_face(face, nullptr, 0), "not a flat shape");
}

TEST(grow_and_round) {
    Occ face = rect(0, 0, 20, 10);
    Occ grown = occ_offset_flat(face, 2);
    OK(grown);
    NEAR(occ_area(grown), 200 + 2 * 2 * 30 + PI * 4, 1e-6);
    NEAR(facing(grown).z, 1, 1e-12);
    Occ shrunk = occ_offset_flat(face, -2);
    OK(shrunk);
    NEAR(occ_area(shrunk), 16 * 6, 1e-6);
    Occ nothing = occ_offset_flat(face, -5);
    OK(nothing);
    CHECK(occ_empty(nothing));
    CHECK(occ_empty(occ_offset_flat(face, -30)));
    Occ disc = occ_face(circle(0, 0, 4), nullptr, 0);
    NEAR(occ_area(occ_offset_flat(disc, 1)), PI * 25, 1e-6);
    NEAR(occ_area(occ_offset_flat(disc, -1)), PI * 9, 1e-6);
    CHECK(occ_empty(occ_offset_flat(disc, -4)));
    CHECK(occ_empty(occ_offset_flat(disc, -7)));

    Occ hole = circle(10, 5, 2);
    Occ holed =
        occ_face(occ_wire((Occ[]){occ_line((V){0, 0, 0}, (V){20, 0, 0}), occ_line((V){20, 0, 0}, (V){20, 10, 0}),
                                  occ_line((V){20, 10, 0}, (V){0, 10, 0}), occ_line((V){0, 10, 0}, (V){0, 0, 0})},
                          4),
                 &hole, 1);
    OK(holed);
    Occ thicker = occ_offset_flat(holed, 1); // the hole shrinks
    OK(thicker);
    NEAR(occ_area(thicker), 200 + 60 + PI - PI, 1e-6);
    CHECK(occ_valid(thicker));
    Occ filled = occ_offset_flat(holed, 3); // the hole goes
    OK(filled);
    NEAR(occ_area(filled), 200 + 2 * 3 * 30 + PI * 9, 1e-6);
    Occ thinner = occ_offset_flat(holed, -1);
    OK(thinner);
    NEAR(occ_area(thinner), 18 * 8 - PI * 9, 1e-6);
    Occ split = occ_offset_flat(holed, -2); // the hole reaches the edges and cuts it in two
    OK(split);
    CHECK_INT(count(split, OCC_FACE), 2);
    // Two shapes that grow into each other become one.
    Occ pair = occ_compound((Occ[]){rect(0, 0, 5, 5), rect(6, 0, 11, 5)}, 2);
    Occ merged = occ_offset_flat(pair, 1);
    OK(merged);
    CHECK_INT(count(merged, OCC_FACE), 1);
    // A dumbbell shrinks into two pieces.
    Occ bell = occ_join((Occ[]){rect(0, 0, 10, 10), rect(9, 4, 21, 6), rect(20, 0, 30, 10)}, 3);
    Occ halves = occ_offset_flat(bell, -2);
    OK(halves);
    CHECK_INT(count(halves, OCC_FACE), 2);
    // Two 6 x 6 squares, each with a little bulge at the mouth of the neck, where the arcs about its corners run.
    NEAR(occ_area(halves), 72.347108, 1e-5);
    REFUSED(occ_offset_flat(occ_box((V){0, 0, 0}, (V){1, 1, 1}), 1), "flat");
    REFUSED(occ_offset_flat(circle(0, 0, 1), 1), "flat");
    REFUSED(occ_offset_flat(face, NAN), "number");

    Occ round = occ_round_corners(face, 2);
    OK(round);
    NEAR(occ_area(round), 200 - (4 - PI) * 4, 1e-9);
    CHECK(occ_valid(round));
    Occ again = occ_round_corners(round, 1); // no corner is left
    OK(again);
    NEAR(occ_area(again), occ_area(round), 1e-9);
    NEAR(occ_area(occ_round_corners(disc, 1)), PI * 16, 1e-9);
    Occ round_holed = occ_round_corners(holed, 1);
    OK(round_holed);
    NEAR(occ_area(round_holed), 200 - (4 - PI) - PI * 4, 1e-9);
    Occ round_two = occ_round_corners(pair, 1);
    OK(round_two);
    NEAR(occ_area(round_two), 50 - 2 * (4 - PI), 1e-9);
    // A shape that looks down, as a mirrored one does, still looks down afterwards.
    Mat over = {{{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, -1, 0}}}, across = {{{-1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}}};
    // A circle drawn or mirrored to face away still grows outward.
    Occ away = occ_face(occ_ellipse_arc((V){0, 0, 0}, (V){0, 0, -1}, (V){1, 0, 0}, 4, 4, 0, 360), nullptr, 0);
    Occ circles[] = {disc, away, occ_transformed(disc, over), occ_transformed(disc, across)};
    for (int i = 0; i < 4; i++) {
        Occ bigger = occ_offset_flat(circles[i], 1), smaller = occ_offset_flat(circles[i], -1);
        OK(bigger);
        OK(smaller);
        NEAR(occ_area(bigger), PI * 25, 1e-6);
        NEAR(occ_area(smaller), PI * 9, 1e-6);
        NEAR(facing(bigger).z, facing(circles[i]).z, 1e-12);
    }
    Occ down = occ_transformed(holed, over);
    OK(down);
    NEAR(facing(down).z, -1, 1e-12);
    Occ grown_down = occ_offset_flat(down, 1), shrunk_down = occ_offset_flat(down, -1);
    OK(grown_down);
    OK(shrunk_down);
    NEAR(facing(grown_down).z, -1, 1e-12);
    NEAR(facing(shrunk_down).z, -1, 1e-12);
    NEAR(occ_area(shrunk_down), 18 * 8 - PI * 9, 1e-6);
    Occ round_down = occ_round_corners(down, 1);
    OK(round_down);
    NEAR(facing(round_down).z, -1, 1e-12);
    NEAR(occ_area(round_down), 200 - (4 - PI) - PI * 4, 1e-9);
    REFUSED(occ_round_corners(face, 8), "radius");
    REFUSED(occ_round_corners(face, 0), "radius");
    REFUSED(occ_round_corners(occ_box((V){0, 0, 0}, (V){1, 1, 1}), 0.1), "fillet");
}

TEST(letters) {
    Occ words = occ_text("Bo8", 10, nullptr);
    OK(words);
    CHECK_INT(count(words, OCC_FACE), 3);
    Occ *faces;
    int n = occ_subs(words, OCC_FACE, &faces), holes = 0;
    for (int i = 0; i < n; i++) {
        Occ *wires;
        holes += occ_subs(faces[i], OCC_WIRE, &wires) - 1;
        CHECK(occ_valid(faces[i]));
        CHECK(occ_area(faces[i]) > 0);
        NEAR(facing(faces[i]).z, 1, 1e-9);
    }
    CHECK_INT(holes, 5); // B two, o one, 8 two
    Bounds b;
    CHECK(occ_bounds(words, &b));
    NEAR(b.min.z, 0, 1e-6);
    NEAR(b.max.z, 0, 1e-6);
    CHECK(b.min.x >= -0.5 && b.min.x < 2);
    CHECK(b.size.y > 5 && b.size.y < 10);
    CHECK(b.size.x > 10 && b.size.x < 25);
    Occ solid = occ_extrude(words, (V){0, 0, 2}, 0);
    OK(solid);
    CHECK_INT(count(solid, OCC_SOLID), 3);
    NEAR(occ_volume(solid), 2 * occ_area(words), 1e-6);
    CHECK(occ_valid(solid));
    // Engraving: cutting letters out of a plate.
    Occ plate = occ_box((V){-2, -3, 0}, (V){30, 16, 3});
    Occ engraved = occ_cut(plate, (Occ[]){occ_moved(solid, (Mat){{{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 1}}})}, 1);
    OK(engraved);
    CHECK(occ_valid(engraved));
    NEAR(occ_volume(engraved), 30 * 16 * 3 - 2 * occ_area(words), 1e-4);

    Occ spaces = occ_text("   ", 10, nullptr);
    OK(spaces);
    CHECK(occ_empty(spaces));
    CHECK(occ_empty(occ_text("", 10, nullptr)));
    OK(occ_text("Grün 3 µm\nzwei", 8, nullptr));
    REFUSED(occ_text("a", 0, nullptr), "size");
    REFUSED(occ_text("a", 10, "/nonexistent.ttf"), "no font file");
    REFUSED(occ_text("a", 10, "Makefile"), "font");
    REFUSED(occ_text(nullptr, 10, nullptr), "words");
    OK(occ_text("Aa", 10, "src/cad/aileron.ttf"));
    // A font of icons only, where there is one, has no letters to draw: that is said, not passed over.
    FILE *icons = fopen("/usr/share/fonts/omarchy/omarchy.ttf", "rb");
    if (icons) {
        fclose(icons);
        REFUSED(occ_text("qzj", 10, "/usr/share/fonts/omarchy/omarchy.ttf"), "none of these letters");
    }
}

TEST_MAIN
