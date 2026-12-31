// The shim's solids, booleans, rounding and sweeps, against the formulas.
#include "cad/occ.h"
#include "test.h"
#include <math.h>

static constexpr double PI = 3.14159265358979323846;

#define NEAR(got, want, tol)                                                                                           \
    do {                                                                                                               \
        double g_ = (got), w_ = (want);                                                                                \
        test_checks++;                                                                                                 \
        if (!(fabs(g_ - w_) <= (tol))) CHECK_FAILED("%s: got %.10g, want %.10g", #got, g_, w_);                        \
    } while (0)
#define OK(shape)                                                                                                      \
    do {                                                                                                               \
        test_checks++;                                                                                                 \
        if (!(shape)) CHECK_FAILED("%s failed: %s", #shape, occ_error());                                              \
    } while (0)
// A call that must fail, with these words in its error.
#define REFUSED(call, words)                                                                                           \
    do {                                                                                                               \
        test_checks++;                                                                                                 \
        if (call)                                                                                                      \
            CHECK_FAILED("%s did not fail", #call);                                                                    \
        else if (!strstr(occ_error(), words))                                                                          \
            CHECK_FAILED("%s: error \"%s\" lacks \"%s\"", #call, occ_error(), words);                                  \
    } while (0)

static int count(Occ s, OccKind kind) {
    Occ *out;
    return occ_subs(s, kind, &out);
}

static Occ sub(Occ s, OccKind kind, int i) {
    Occ *out;
    int n = occ_subs(s, kind, &out);
    return i < n ? out[i] : nullptr;
}

static Mat shift(double x, double y, double z) { return (Mat){{{1, 0, 0, x}, {0, 1, 0, y}, {0, 0, 1, z}}}; }

static void check_box(Occ s, V min, V max, double tol) {
    Bounds b;
    CHECK(occ_bounds(s, &b));
    NEAR(b.min.x, min.x, tol);
    NEAR(b.min.y, min.y, tol);
    NEAR(b.min.z, min.z, tol);
    NEAR(b.max.x, max.x, tol);
    NEAR(b.max.y, max.y, tol);
    NEAR(b.max.z, max.z, tol);
}

static Occ polyline(const V *p, int n) {
    Occ edges[64];
    for (int i = 0; i < n; i++) edges[i] = occ_line(p[i], p[(i + 1) % n]);
    return occ_wire(edges, n);
}

static Occ rect(double x0, double y0, double x1, double y1) {
    V p[4] = {{x0, y0, 0}, {x1, y0, 0}, {x1, y1, 0}, {x0, y1, 0}};
    return occ_face(polyline(p, 4), nullptr, 0);
}

static Occ circle(V at, V normal, V x, double r) { return occ_ellipse_arc(at, normal, x, r, r, 0, 360); }

static Occ disc(double cx, double cy, double r) {
    return occ_face(circle((V){cx, cy, 0}, (V){0, 0, 1}, (V){1, 0, 0}, r), nullptr, 0);
}

TEST(simple_solids) {
    Occ box = occ_box((V){-5, -10, 0}, (V){10, 20, 30});
    OK(box);
    NEAR(occ_volume(box), 6000, 1e-9);
    NEAR(occ_area(box), 2 * (200 + 300 + 600), 1e-9);
    check_box(box, (V){-5, -10, 0}, (V){5, 10, 30}, 1e-6);
    CHECK_INT(count(box, OCC_FACE), 6);
    CHECK_INT(count(box, OCC_EDGE), 12);
    CHECK_INT(count(box, OCC_VERTEX), 8);
    CHECK_INT(count(box, OCC_SOLID), 1);
    CHECK_INT(occ_kind(box), OCC_SOLID);
    CHECK(occ_valid(box));
    CHECK(!occ_empty(box));
    V c = occ_centre(box);
    NEAR(c.x, 0, 1e-9);
    NEAR(c.z, 15, 1e-9);

    Occ cylinder = occ_cylinder(3, 7);
    NEAR(occ_volume(cylinder), PI * 9 * 7, 1e-6);
    NEAR(occ_area(cylinder), 2 * PI * 3 * 7 + 2 * PI * 9, 1e-6);
    check_box(cylinder, (V){-3, -3, 0}, (V){3, 3, 7}, 1e-6);
    Occ cone = occ_cone(5, 2, 9);
    NEAR(occ_volume(cone), PI * 9 / 3 * (25 + 10 + 4), 1e-6);
    NEAR(occ_volume(occ_cone(5, 0, 9)), PI * 9 / 3 * 25, 1e-6);
    NEAR(occ_volume(occ_cone(0, 5, 9)), PI * 9 / 3 * 25, 1e-6);
    NEAR(occ_volume(occ_cone(4, 4, 2)), PI * 32, 1e-6);
    NEAR(occ_volume(occ_sphere(4)), 4.0 / 3 * PI * 64, 1e-6);
    NEAR(occ_volume(occ_torus(10, 2)), 2 * PI * PI * 10 * 4, 1e-6);
    check_box(occ_torus(10, 2), (V){-12, -12, -2}, (V){12, 12, 2}, 1e-6);

    REFUSED(occ_box((V){0, 0, 0}, (V){0, 1, 1}), "box: the x size must be greater than 0");
    REFUSED(occ_box((V){0, 0, 0}, (V){1, -1, 1}), "y size");
    REFUSED(occ_box((V){NAN, 0, 0}, (V){1, 1, 1}), "must be a number");
    REFUSED(occ_cylinder(INFINITY, 1), "must be a number");
    REFUSED(occ_cylinder(1, 0), "height");
    REFUSED(occ_cone(0, 0, 1), "one of the two radii");
    REFUSED(occ_cone(-1, 1, 1), "negative");
    REFUSED(occ_sphere(1e9), "outside");
    REFUSED(occ_torus(2, 2), "smaller");
    CHECK_INT(occ_volume(nullptr), 0);
}

TEST(places) {
    Occ box = occ_box((V){0, 0, 0}, (V){1, 2, 3});
    Occ moved = occ_moved(box, shift(10, 0, 0));
    OK(moved);
    CHECK(occ_partner(box, moved));
    CHECK(!occ_same(box, moved));
    CHECK(occ_same(box, box));
    CHECK(occ_key(box) != occ_key(moved));
    check_box(moved, (V){10, 0, 0}, (V){11, 2, 3}, 1e-6);
    NEAR(occ_place(moved).m[0][3], 10, 1e-12);
    Occ twice = occ_moved(moved, shift(0, 5, 0));
    check_box(twice, (V){10, 5, 0}, (V){11, 7, 3}, 1e-6);
    CHECK(occ_same(occ_unplaced(twice), box));

    double a = 37 * PI / 180;
    Mat turn = {{{cos(a), -sin(a), 0, 0}, {sin(a), cos(a), 0, 0}, {0, 0, 1, 0}}};
    Occ unmoved = occ_moved(box, shift(0, 0, 0));
    CHECK(occ_same(unmoved, box));
    Occ turned = box;
    for (int i = 0; i < 200; i++) turned = occ_moved(turned, turn); // rounding must not add up to a refusal
    OK(turned);
    NEAR(occ_volume(turned), 6, 1e-9);

    Mat mirror = {{{-1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}}};
    Occ image = occ_transformed(box, mirror);
    OK(image);
    NEAR(occ_volume(image), 6, 1e-9);
    CHECK(occ_valid(image));
    check_box(image, (V){-1, 0, 0}, (V){0, 2, 3}, 1e-6);
    Mat twice_size = {{{2, 0, 0, 0}, {0, 2, 0, 0}, {0, 0, 2, 0}}};
    NEAR(occ_volume(occ_transformed(box, twice_size)), 48, 1e-9);
    // A flat shape looks the mirrored way, alone and in a group; so extrude() goes where the picture says.
    V corners[3] = {{1, 0, 0}, {4, 0, 0}, {1, 2, 0}};
    Occ triangle = occ_face(polyline(corners, 3), nullptr, 0);
    Occ upright = occ_transformed(triangle, (Mat){{{1, 0, 0, 0}, {0, 0, -1, 0}, {0, 1, 0, 0}}});
    Mat across = {{{1, 0, 0, 0}, {0, -1, 0, 0}, {0, 0, 1, 0}}}; // in the plane y = 0
    Occ pair = occ_compound((Occ[]){upright, triangle}, 2);
    Occ sources[] = {triangle, upright, pair},
        images[] = {occ_transformed(triangle, mirror), occ_transformed(upright, across), occ_transformed(pair, mirror)};
    Mat mats[] = {mirror, across, mirror};
    for (int i = 0; i < 3; i++) {
        OK(images[i]);
        Occ *before, *after;
        int faces = occ_subs(sources[i], OCC_FACE, &before);
        CHECK_INT(occ_subs(images[i], OCC_FACE, &after), faces);
        for (int k = 0; k < faces; k++) {
            OccFace info;
            OccPoint p, q;
            CHECK(occ_face_info(before[k], &info) && occ_face_at(before[k], info.u0, info.v0, &p));
            CHECK(occ_face_info(after[k], &info) && occ_face_at(after[k], info.u0, info.v0, &q));
            V n = p.normal;
            const double (*m)[4] = mats[i].m;
            NEAR(q.normal.x, m[0][0] * n.x + m[0][1] * n.y + m[0][2] * n.z, 1e-9);
            NEAR(q.normal.y, m[1][0] * n.x + m[1][1] * n.y + m[1][2] * n.z, 1e-9);
            NEAR(q.normal.z, m[2][0] * n.x + m[2][1] * n.y + m[2][2] * n.z, 1e-9);
            CHECK(occ_area(after[k]) > 2.99);
        }
    }
    Occ prism = occ_extrude(images[0], (V){0, 0, 2}, 0);
    OK(prism);
    NEAR(occ_volume(prism), 6, 1e-9);
    CHECK(occ_valid(prism));
    Mat stretch = {{{2, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}}};
    REFUSED(occ_transformed(box, stretch), "evenly");
    REFUSED(occ_moved(box, mirror), "only turn and move");
    Mat flat = {};
    REFUSED(occ_moved(box, flat), "point");
}

TEST(booleans) {
    Occ a = occ_box((V){0, 0, 0}, (V){10, 10, 10});
    Occ b = occ_box((V){5, 0, 0}, (V){10, 10, 10});
    Occ far = occ_box((V){50, 0, 0}, (V){1, 1, 1});
    Occ inside = occ_box((V){1, 1, 1}, (V){2, 2, 2});
    Occ beside = occ_box((V){10, 0, 0}, (V){10, 10, 10});

    Occ joined = occ_join((Occ[]){a, b}, 2);
    OK(joined);
    NEAR(occ_volume(joined), 1500, 1e-6);
    CHECK_INT(count(joined, OCC_FACE), 6); // one plane each side after cleaning
    CHECK_INT(occ_kind(joined), OCC_SOLID);
    Occ touching = occ_join((Occ[]){a, beside}, 2);
    CHECK_INT(count(touching, OCC_SOLID), 1);
    CHECK_INT(count(touching, OCC_FACE), 6);
    Occ apart = occ_join((Occ[]){a, far}, 2);
    CHECK_INT(count(apart, OCC_SOLID), 2);
    NEAR(occ_volume(apart), 1001, 1e-6);
    NEAR(occ_volume(occ_join((Occ[]){a, inside}, 2)), 1000, 1e-6);
    NEAR(occ_volume(occ_join((Occ[]){apart, b}, 2)), 1501, 1e-6); // a compound as one of the items
    CHECK(occ_same(occ_join((Occ[]){a}, 1), a) || occ_volume(occ_join((Occ[]){a}, 1)) == 1000);
    CHECK(occ_empty(occ_join(nullptr, 0)));
    NEAR(occ_volume(occ_join((Occ[]){nullptr, a, occ_join(nullptr, 0)}, 3)), 1000, 1e-6);

    Occ many[40];
    for (int i = 0; i < 40; i++) many[i] = occ_box((V){i * 4, 0, 0}, (V){5, 5, 5});
    Occ row = occ_join(many, 40);
    OK(row);
    NEAR(occ_volume(row), 161 * 25, 1e-5);
    CHECK_INT(count(row, OCC_FACE), 6);

    Occ less = occ_cut(a, (Occ[]){inside}, 1);
    OK(less);
    NEAR(occ_volume(less), 992, 1e-6);
    CHECK(occ_valid(less));
    NEAR(occ_volume(occ_cut(a, (Occ[]){b}, 1)), 500, 1e-6);
    NEAR(occ_volume(occ_cut(a, (Occ[]){far}, 1)), 1000, 1e-6);
    NEAR(occ_volume(occ_cut(a, nullptr, 0)), 1000, 1e-6);
    Occ gone = occ_cut(inside, (Occ[]){a}, 1);
    OK(gone);
    CHECK(occ_empty(gone));
    NEAR(occ_volume(gone), 0, 0);
    Occ drills[4];
    for (int i = 0; i < 4; i++) drills[i] = occ_moved(occ_cylinder(1, 10), shift(2 + i * 2, 5, 0));
    Occ drilled = occ_cut(a, drills, 4);
    NEAR(occ_volume(drilled), 1000 - 4 * PI * 10, 1e-4);
    CHECK(occ_valid(drilled));

    NEAR(occ_volume(occ_common(a, b)), 500, 1e-6);
    NEAR(occ_volume(occ_common(a, inside)), 8, 1e-6);
    CHECK(occ_empty(occ_common(a, far)));
    CHECK(occ_empty(occ_common(a, beside)) || occ_volume(occ_common(a, beside)) == 0);
    NEAR(occ_volume(occ_common(apart, b)), 500, 1e-6);
    CHECK(occ_empty(occ_common(gone, a)));

    Occ lower = occ_half(a, (V){0, 0, 4}, (V){0, 0, -1});
    OK(lower);
    NEAR(occ_volume(lower), 400, 1e-6);
    check_box(lower, (V){0, 0, 0}, (V){10, 10, 4}, 1e-5);
    NEAR(occ_volume(occ_half(a, (V){3, 0, 0}, (V){1, 0, 0})), 700, 1e-6);
    NEAR(occ_volume(occ_half(a, (V){5, 5, 5}, (V){1, 1, 1})), 500, 1e-6);
    CHECK(occ_empty(occ_half(a, (V){0, 0, 20}, (V){0, 0, 1})));
    NEAR(occ_volume(occ_half(a, (V){0, 0, 20}, (V){0, 0, -1})), 1000, 1e-6);
    REFUSED(occ_half(a, (V){0, 0, 0}, (V){0, 0, 0}), "zero");

    // Flat shapes.
    Occ plate = rect(0, 0, 10, 10), over = rect(5, 0, 15, 10);
    NEAR(occ_area(occ_join((Occ[]){plate, over}, 2)), 150, 1e-6);
    CHECK_INT(count(occ_join((Occ[]){plate, over}, 2), OCC_FACE), 1);
    NEAR(occ_area(occ_cut(plate, (Occ[]){disc(5, 5, 2)}, 1)), 100 - PI * 4, 1e-6);
    NEAR(occ_area(occ_common(plate, over)), 50, 1e-6);
    REFUSED(occ_join((Occ[]){a, plate}, 2), "cannot be joined");
    REFUSED(occ_cut(a, (Occ[]){plate}, 1), "at least as solid");

    Occ compound = occ_compound((Occ[]){a, far}, 2);
    CHECK_INT(occ_kind(compound), OCC_COMPOUND);
    NEAR(occ_volume(compound), 1001, 1e-9);
    Occ *children;
    CHECK_INT(occ_children(compound, &children), 2);
    NEAR(occ_volume(occ_compound((Occ[]){compound, inside}, 2)), 1009, 1e-9);
    CHECK(occ_empty(occ_compound(nullptr, 0)));
}

// The edges of a box that run along z.
static int upright(Occ box, Occ *out) {
    Occ *edges;
    int n = occ_subs(box, OCC_EDGE, &edges), found = 0;
    for (int i = 0; i < n; i++) {
        OccEdge info;
        if (occ_edge_info(edges[i], &info) && info.type == OCC_LINE && fabs(info.axis.z) > 0.99)
            out[found++] = edges[i];
    }
    return found;
}

TEST(fillet_and_chamfer) {
    Occ box = occ_box((V){0, 0, 0}, (V){20, 10, 5});
    Occ edges[12];
    CHECK_INT(upright(box, edges), 4);
    Occ round = occ_fillet(box, edges, 4, 2);
    OK(round);
    NEAR(occ_volume(round), 1000 - (4 - PI) * 4 * 5, 1e-6);
    CHECK(occ_valid(round));
    CHECK_INT(count(round, OCC_FACE), 10);
    Occ broken = occ_chamfer(box, edges, 4, 2);
    OK(broken);
    NEAR(occ_volume(broken), 1000 - 4 * 2 * 5, 1e-6);
    Occ *all;
    int n = occ_subs(box, OCC_EDGE, &all);
    OK(occ_fillet(box, all, n, 1));
    REFUSED(occ_fillet(box, edges, 4, 8), "too large");
    REFUSED(occ_fillet(box, all, n, 30), "fillet");
    REFUSED(occ_chamfer(box, all, n, 30), "chamfer");
    REFUSED(occ_fillet(box, edges, 0, 1), "no edges");
    REFUSED(occ_fillet(box, edges, 4, -1), "greater than 0");
    Occ other = occ_box((V){40, 0, 0}, (V){5, 5, 5});
    REFUSED(occ_fillet(other, edges, 1, 1), "not an edge");
    // Two solids: only the one with the edges changes.
    Occ pair = occ_compound((Occ[]){box, other}, 2);
    Occ half_round = occ_fillet(pair, edges, 4, 2);
    OK(half_round);
    NEAR(occ_volume(half_round), occ_volume(round) + 125, 1e-6);
}

TEST(extrude_and_revolve) {
    Occ plate = rect(0, 0, 10, 6);
    OK(plate);
    Occ solid = occ_extrude(plate, (V){0, 0, 4}, 0);
    NEAR(occ_volume(solid), 240, 1e-9);
    check_box(solid, (V){0, 0, 0}, (V){10, 6, 4}, 1e-6);
    Occ down = occ_extrude(plate, (V){0, 0, -4}, 0);
    NEAR(occ_volume(down), 240, 1e-9);
    check_box(down, (V){0, 0, -4}, (V){10, 6, 0}, 1e-6);
    Occ holed = occ_cut(plate, (Occ[]){disc(3, 3, 1)}, 1);
    NEAR(occ_volume(occ_extrude(holed, (V){0, 0, 2}, 0)), 2 * (60 - PI), 1e-6);
    Occ two = occ_compound((Occ[]){plate, rect(20, 0, 22, 2)}, 2);
    CHECK_INT(count(occ_extrude(two, (V){0, 0, 1}, 0), OCC_SOLID), 2);

    // Tapered: the walls lean inward; a rectangle's frustum has a closed formula.
    double t = tan(10 * PI / 180) * 4, top = (10 - 2 * t) * (6 - 2 * t);
    double mid = (10 - t) * (6 - t), want = 4.0 / 6 * (60 + 4 * mid + top);
    Occ tapered = occ_extrude(plate, (V){0, 0, 4}, 10);
    OK(tapered);
    NEAR(occ_volume(tapered), want, 1e-6);
    check_box(tapered, (V){0, 0, 0}, (V){10, 6, 4}, 1e-5);
    Occ widened = occ_extrude(plate, (V){0, 0, 4}, -10);
    OK(widened);
    CHECK(occ_volume(widened) > 240);
    check_box(widened, (V){-t, -t, 0}, (V){10 + t, 6 + t, 4}, 1e-5);
    Occ tapered_down = occ_extrude(plate, (V){0, 0, -4}, 10);
    NEAR(occ_volume(tapered_down), want, 1e-6);
    check_box(tapered_down, (V){0, 0, -4}, (V){10, 6, 0}, 1e-5);
    // A hole grows as the outline shrinks.
    Occ tapered_holed = occ_extrude(holed, (V){0, 0, 1}, 10);
    OK(tapered_holed);
    double d = tan(10 * PI / 180);
    double frustum = 1.0 / 6 * (60 + 4 * (10 - d) * (6 - d) + (10 - 2 * d) * (6 - 2 * d));
    double bore = PI / 3 * (1 + (1 + d) * (1 + d) + (1 + d));
    NEAR(occ_volume(tapered_holed), frustum - bore, 1e-6);
    CHECK(occ_valid(tapered_holed));
    Occ round = occ_extrude(disc(0, 0, 5), (V){0, 0, 3}, 15);
    double r2 = 5 - 3 * tan(15 * PI / 180);
    NEAR(occ_volume(round), PI * (25 + 5 * r2 + r2 * r2), 1e-6);
    // An ellipse has no drafted cone: it is lofted.
    Occ oval = occ_face(occ_ellipse_arc((V){0, 0, 0}, (V){0, 0, 1}, (V){1, 0, 0}, 8, 5, 0, 360), nullptr, 0);
    Occ tapered_oval = occ_extrude(oval, (V){0, 0, 3}, 10);
    OK(tapered_oval);
    CHECK(occ_valid(tapered_oval));
    CHECK(occ_volume(tapered_oval) < PI * 40 * 3 && occ_volume(tapered_oval) > PI * 30 * 3);
    REFUSED(occ_extrude(plate, (V){0, 0, 40}, 30), "extrude");
    REFUSED(occ_extrude(plate, (V){0, 0, 0}, 0), "height");
    REFUSED(occ_extrude(plate, (V){1, 0, 0}, 0), "out of the plane");
    REFUSED(occ_extrude(solid, (V){0, 0, 1}, 0), "not a solid");
    REFUSED(occ_extrude(occ_line((V){0, 0, 0}, (V){1, 0, 0}), (V){0, 0, 1}, 0), "no face");
    REFUSED(occ_extrude(plate, (V){0, 0, 1}, 90), "89");

    Occ side = rect(5, 0, 7, 3); // turned about the y axis
    Occ ring = occ_revolve(side, (V){0, 0, 0}, (V){0, 1, 0}, 360);
    OK(ring);
    NEAR(occ_volume(ring), PI * (49 - 25) * 3, 1e-6);
    CHECK(occ_valid(ring));
    NEAR(occ_volume(occ_revolve(side, (V){0, 0, 0}, (V){0, 1, 0}, 90)), PI * 24 * 3 / 4, 1e-6);
    Occ other_way = occ_revolve(side, (V){0, 0, 0}, (V){0, 1, 0}, -90);
    NEAR(occ_volume(other_way), PI * 24 * 3 / 4, 1e-6);
    check_box(other_way, (V){0, 0, 0}, (V){7, 3, 7}, 1e-6);
    // Touching the axis is fine, crossing it is not.
    NEAR(occ_volume(occ_revolve(rect(0, 0, 4, 2), (V){0, 0, 0}, (V){0, 1, 0}, 360)), PI * 32, 1e-6);
    REFUSED(occ_revolve(rect(-2, 0, 2, 2), (V){0, 0, 0}, (V){0, 1, 0}, 360), "both sides");
    REFUSED(occ_revolve(side, (V){0, 0, 0}, (V){0, 0, 0}, 90), "zero");
    REFUSED(occ_revolve(side, (V){0, 0, 0}, (V){0, 1, 0}, 400), "360");
    REFUSED(occ_revolve(side, (V){0, 0, 0}, (V){0, 0, 1}, 90), "revolve");
}

TEST(loft_and_sweep) {
    Occ low = rect(-5, -5, 5, 5), high = occ_moved(rect(-3, -3, 3, 3), shift(0, 0, 9));
    Occ frustum = occ_loft((Occ[]){low, high}, 2);
    OK(frustum);
    NEAR(occ_volume(frustum), 9.0 / 3 * (100 + 36 + 60), 1e-6);
    CHECK_INT(count(frustum, OCC_FACE), 6);
    OccFace face;
    CHECK(occ_face_info(sub(frustum, OCC_FACE, 0), &face));
    CHECK_INT(face.type, OCC_PLANE);
    Occ round = occ_loft((Occ[]){disc(0, 0, 5), occ_moved(disc(0, 0, 2), shift(0, 0, 6))}, 2);
    NEAR(occ_volume(round), PI * 6 / 3 * (25 + 4 + 10), 1e-4);
    Occ three = occ_loft(
        (Occ[]){disc(0, 0, 5), occ_moved(disc(0, 0, 3), shift(0, 0, 5)), occ_moved(disc(0, 0, 5), shift(0, 0, 10))}, 3);
    OK(three);
    CHECK(occ_valid(three));
    Occ pipe_low = occ_cut(disc(0, 0, 5), (Occ[]){disc(0, 0, 3)}, 1);
    Occ pipe = occ_loft((Occ[]){pipe_low, occ_moved(pipe_low, shift(0, 0, 4))}, 2);
    OK(pipe);
    NEAR(occ_volume(pipe), PI * 16 * 4, 1e-4);
    REFUSED(occ_loft((Occ[]){low}, 1), "two");
    REFUSED(occ_loft((Occ[]){low, pipe_low}, 2), "holes");
    REFUSED(occ_loft((Occ[]){low, frustum}, 2), "one flat shape");
    REFUSED(occ_loft((Occ[]){low, low}, 2), "loft");

    Occ up = occ_line((V){0, 0, 0}, (V){0, 0, 20});
    Occ rod = occ_sweep(disc(0, 0, 2), up);
    OK(rod);
    NEAR(occ_volume(rod), PI * 4 * 20, 1e-6);
    // A corner is mitred: the volume is the area times the length of the middle line.
    Occ elbow = occ_wire((Occ[]){up, occ_line((V){0, 0, 20}, (V){30, 0, 20})}, 2);
    Occ bent = occ_sweep(disc(0, 0, 2), elbow);
    OK(bent);
    NEAR(occ_volume(bent), PI * 4 * 50, 1e-4);
    CHECK(occ_valid(bent));
    Occ tube = occ_sweep(occ_cut(disc(0, 0, 2), (Occ[]){disc(0, 0, 1)}, 1), elbow);
    OK(tube);
    NEAR(occ_volume(tube), PI * 3 * 50, 1e-4);
    Occ arc = occ_arc((V){0, 0, 0}, (V){10 - 10 * cos(PI / 4), 0, 10 * sin(PI / 4)}, (V){10, 0, 10});
    Occ quarter = occ_sweep(disc(0, 0, 1), arc);
    OK(quarter);
    NEAR(occ_volume(quarter), PI * 10 * PI / 2, 1e-4);
    Occ ring = occ_sweep(occ_face(circle((V){10, 0, 0}, (V){0, 1, 0}, (V){1, 0, 0}, 1), nullptr, 0),
                         circle((V){0, 0, 0}, (V){0, 0, 1}, (V){1, 0, 0}, 10));
    OK(ring);
    NEAR(occ_volume(ring), 2 * PI * PI * 10, 1e-4);

    Occ helix = occ_helix(10, 4, 20);
    OK(helix);
    double turn = hypot(2 * PI * 10, 4);
    NEAR(occ_length(helix), 5 * turn, 1e-3);
    check_box(helix, (V){-10, -10, 0}, (V){10, 10, 20}, 1e-3);
    V start = occ_edge_at(helix, 0);
    NEAR(start.x, 10, 1e-6);
    NEAR(start.y, 0, 1e-6);
    NEAR(start.z, 0, 1e-6);
    // A thread: the profile stands in the plane through the axis, and stays in such a plane all the way up.
    V corners[3] = {{10, 0, -1}, {11.5, 0, 0}, {10, 0, 1}};
    Occ tooth = occ_face(polyline(corners, 3), nullptr, 0);
    OK(tooth);
    Occ thread = occ_sweep(tooth, helix);
    OK(thread);
    CHECK(occ_valid(thread));
    double centroid = 10 + 0.5;
    NEAR(occ_volume(thread), 1.5 * 2 * PI * centroid * 5, 1);
    check_box(thread, (V){-11.5, -11.5, -1}, (V){11.5, 11.5, 21}, 0.05);

    REFUSED(occ_sweep(disc(0, 0, 2), occ_line((V){0, 0, 0}, (V){10, 0, 0})), "across");
    REFUSED(occ_sweep(rod, up), "not a solid");
    REFUSED(occ_sweep(disc(0, 0, 2), disc(0, 0, 2)), "path");
    REFUSED(occ_sweep(disc(0, 0, 2), occ_compound((Occ[]){up, occ_line((V){5, 0, 0}, (V){9, 0, 0})}, 2)), "one line");
    REFUSED(occ_helix(10, 0, 5), "pitch");
    REFUSED(occ_helix(1, 1e-5, 100), "turns");
}

TEST(offset_and_hollow) {
    Occ box = occ_box((V){0, 0, 0}, (V){20, 20, 20});
    Occ grown = occ_offset(box, 2, nullptr, 0);
    OK(grown);
    // Arc joins: the box, six slabs, twelve quarter cylinders, eight eighth spheres.
    NEAR(occ_volume(grown), 8000 + 6 * 400 * 2 + 12 * PI * 4 / 4 * 20 + 4.0 / 3 * PI * 8, 1e-4);
    CHECK(occ_valid(grown));
    check_box(grown, (V){-2, -2, -2}, (V){22, 22, 22}, 1e-4);
    Occ shrunk = occ_offset(box, -2, nullptr, 0);
    OK(shrunk);
    NEAR(occ_volume(shrunk), 16 * 16 * 16, 1e-4);

    Occ *faces;
    int n = occ_subs(box, OCC_FACE, &faces);
    Occ top = nullptr;
    for (int i = 0; i < n; i++) {
        V c = occ_centre(faces[i]);
        if (fabs(c.z - 20) < 1e-9) top = faces[i];
    }
    REQUIRE(top);
    Occ cup = occ_offset(box, -2, &top, 1);
    OK(cup);
    NEAR(occ_volume(cup), 8000 - 16 * 16 * 18, 1e-4);
    CHECK_INT(occ_kind(cup), OCC_SOLID);
    CHECK(occ_valid(cup));
    check_box(cup, (V){0, 0, 0}, (V){20, 20, 20}, 1e-4);
    Occ outside = occ_offset(box, 2, &top, 1);
    OK(outside);
    CHECK(occ_valid(outside));
    check_box(outside, (V){-2, -2, -2}, (V){22, 22, 20}, 1e-4);
    CHECK(occ_volume(outside) > 0);

    Occ can = occ_cylinder(10, 30);
    Occ *round;
    n = occ_subs(can, OCC_FACE, &round);
    Occ lid = nullptr;
    for (int i = 0; i < n; i++) {
        OccFace info;
        if (occ_face_info(round[i], &info) && info.type == OCC_PLANE && occ_centre(round[i]).z > 29) lid = round[i];
    }
    REQUIRE(lid);
    Occ jar = occ_offset(can, -1.5, &lid, 1);
    OK(jar);
    NEAR(occ_volume(jar), PI * 100 * 30 - PI * 8.5 * 8.5 * 28.5, 1e-4);

    REFUSED(occ_offset(box, -12, nullptr, 0), "offset");
    REFUSED(occ_offset(box, -10, nullptr, 0), "offset");
    REFUSED(occ_offset(box, -15, &top, 1), "too thick");
    REFUSED(occ_offset(can, -11, &lid, 1), "hollow");
    REFUSED(occ_offset(box, 0, nullptr, 0), "0");
    REFUSED(occ_offset(box, -1, &lid, 1), "not a face");
    REFUSED(occ_offset(rect(0, 0, 1, 1), 1, nullptr, 0), "solid");
}

TEST_MAIN
