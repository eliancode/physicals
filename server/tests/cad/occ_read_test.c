// The shim's reading of faces and edges, rays, point tests, distances and triangles.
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

static int subs(Occ s, OccKind kind, Occ **out) { return occ_subs(s, kind, out); }

static Mat shift(double x, double y, double z) { return (Mat){{{1, 0, 0, x}, {0, 1, 0, y}, {0, 0, 1, z}}}; }

// The first face of this surface type.
static Occ face_of_type(Occ s, OccSurface type, OccFace *info) {
    Occ *faces;
    int n = subs(s, OCC_FACE, &faces);
    for (int i = 0; i < n; i++)
        if (occ_face_info(faces[i], info) && info->type == type) return faces[i];
    return nullptr;
}

static double dot(V a, V b) { return a.x * b.x + a.y * b.y + a.z * b.z; }

TEST(faces_of_every_surface) {
    OccFace info;
    OccPoint p;
    Occ box = occ_box((V){0, 0, 0}, (V){1, 2, 3});
    Occ *faces;
    REQUIRE(subs(box, OCC_FACE, &faces) == 6);
    int up = 0;
    for (int i = 0; i < 6; i++) {
        REQUIRE(occ_face_info(faces[i], &info));
        CHECK_INT(info.type, OCC_PLANE);
        CHECK(occ_face_at(faces[i], (info.u0 + info.u1) / 2, (info.v0 + info.v1) / 2, &p));
        V out = {p.at.x - 0.5, p.at.y - 1, p.at.z - 1.5};
        CHECK(dot(out, p.normal) > 0); // normals point out of the solid
        NEAR(fabs(dot(info.axis, p.normal)), 1, 1e-12);
        CHECK(info.reversed == (dot(info.axis, p.normal) < 0));
        CHECK(occ_face_has(faces[i], (info.u0 + info.u1) / 2, (info.v0 + info.v1) / 2));
        CHECK(!occ_face_has(faces[i], info.u1 + 1, info.v1 + 1));
        if (p.normal.z > 0.5) up++;
    }
    CHECK_INT(up, 1);

    Occ drilled =
        occ_cut(occ_box((V){0, 0, 0}, (V){20, 20, 5}), (Occ[]){occ_moved(occ_cylinder(3, 20), shift(10, 10, -1))}, 1);
    Occ bore = face_of_type(drilled, OCC_CYLINDER, &info);
    REQUIRE(bore);
    NEAR(info.r, 3, 1e-12);
    NEAR(info.origin.x, 10, 1e-9);
    NEAR(fabs(info.axis.z), 1, 1e-12);
    CHECK(info.reversed);
    CHECK(occ_face_at(bore, info.u0, (info.v0 + info.v1) / 2, &p));
    CHECK((10 - p.at.x) * p.normal.x + (10 - p.at.y) * p.normal.y > 0); // into the hole
    NEAR(occ_area(bore), 2 * PI * 3 * 5, 1e-6);
    Occ top = nullptr;
    int n = subs(drilled, OCC_FACE, &faces);
    for (int i = 0; i < n; i++)
        if (occ_face_info(faces[i], &info) && info.type == OCC_PLANE && occ_centre(faces[i]).z > 4.9) top = faces[i];
    REQUIRE(top);
    REQUIRE(occ_face_info(top, &info));
    // The point above the hole's axis is not on the face.
    double u = 10 - info.origin.x, v = 10 - info.origin.y;
    CHECK(!occ_face_has(top, u, v));
    CHECK(occ_face_has(top, u + 5, v));
    Occ *wires;
    CHECK_INT(subs(top, OCC_WIRE, &wires), 2);

    Occ cone = face_of_type(occ_cone(5, 2, 4), OCC_CONE, &info);
    REQUIRE(cone);
    NEAR(info.r, 5, 1e-9);
    NEAR(info.r2, -atan(3.0 / 4), 1e-9);
    Occ sphere = face_of_type(occ_sphere(3), OCC_SPHERE, &info);
    REQUIRE(sphere);
    NEAR(info.r, 3, 1e-12);
    CHECK(!occ_face_at(sphere, info.u0, info.v1, &p)); // the pole has no normal
    CHECK(occ_face_at(sphere, info.u0, 0, &p));
    NEAR(dot(p.normal, p.at), 3, 1e-9);
    REQUIRE(face_of_type(occ_torus(8, 2), OCC_TORUS, &info));
    NEAR(info.r, 8, 1e-12);
    NEAR(info.r2, 2, 1e-12);

    V wave[4] = {{0, 0, 0}, {3, 4, 0}, {6, -4, 0}, {9, 0, 0}};
    Occ curve = occ_spline(wave, 4), bezier = occ_bezier(wave, 4);
    Occ outline = occ_wire((Occ[]){curve, occ_line(wave[3], (V){9, -8, 0}), occ_line((V){9, -8, 0}, (V){0, -8, 0}),
                                   occ_line((V){0, -8, 0}, wave[0])},
                           4);
    Occ wavy = occ_extrude(occ_face(outline, nullptr, 0), (V){0, 0, 2}, 0);
    REQUIRE(wavy);
    CHECK(face_of_type(wavy, OCC_EXTRUSION, &info));
    Occ lathe =
        occ_revolve(occ_face(occ_wire((Occ[]){bezier, occ_line(wave[3], (V){9, 9, 0}),
                                              occ_line((V){9, 9, 0}, (V){0, 9, 0}), occ_line((V){0, 9, 0}, wave[0])},
                                      4),
                             nullptr, 0),
                    (V){0, 9, 0}, (V){0, 1, 0}, 360);
    if (lathe) CHECK(face_of_type(lathe, OCC_REVOLUTION, &info));
    Occ lofted =
        occ_loft((Occ[]){occ_face(occ_ellipse_arc((V){0, 0, 0}, (V){0, 0, 1}, (V){1, 0, 0}, 6, 3, 0, 360), nullptr, 0),
                         occ_face(occ_ellipse_arc((V){0, 0, 5}, (V){0, 0, 1}, (V){1, 0, 0}, 2, 2, 0, 360), nullptr, 0)},
                 2);
    REQUIRE(lofted);
    CHECK(face_of_type(lofted, OCC_BSPLINE, &info));
    CHECK(!occ_face_info(box, &info));
    CHECK(!occ_face_info(nullptr, &info));
}

TEST(edges) {
    OccEdge info;
    Occ cylinder = occ_cylinder(4, 6);
    Occ *edges, *faces;
    int n = subs(cylinder, OCC_EDGE, &edges), circles = 0, lines = 0;
    CHECK_INT(n, 3);
    for (int i = 0; i < n; i++) {
        REQUIRE(occ_edge_info(edges[i], &info));
        CHECK(!info.degenerate);
        if (info.type == OCC_CIRCLE) {
            circles++;
            NEAR(info.r, 4, 1e-12);
            NEAR(info.length, 8 * PI, 1e-9);
            NEAR(fabs(info.axis.z), 1, 1e-12);
            NEAR(info.centre.x, 0, 1e-12);
            V mid = occ_edge_at(edges[i], (info.t0 + info.t1) / 2);
            NEAR(mid.x, -4, 1e-9);
            V *points;
            int count = occ_edge_points(edges[i], nullptr, 0.5, &points);
            CHECK_INT(count, 50); // int(length / step), between 8 and 96
            for (int k = 1; k < count; k++)
                NEAR(hypot(points[k].x - points[k - 1].x, points[k].y - points[k - 1].y), 8 * sin(PI / 49), 1e-6);
            CHECK_INT(occ_edge_points(edges[i], nullptr, 100, &points), 8);
            CHECK_INT(occ_edge_points(edges[i], nullptr, 0.001, &points), 96);
            NEAR(points[0].x, info.start.x, 1e-9);
            NEAR(points[95].x, info.end.x, 1e-9);
        } else {
            lines++;
            CHECK_INT(info.type, OCC_LINE);
            NEAR(info.length, 6, 1e-12);
            V *points;
            CHECK_INT(occ_edge_points(edges[i], nullptr, 0.1, &points), 2);
            NEAR(points[0].z, info.start.z, 1e-12);
            NEAR(points[1].z, info.end.z, 1e-12);
        }
    }
    CHECK_INT(circles, 2);
    CHECK_INT(lines, 1);

    // The seam of the round face gives no points on it.
    OccFace face;
    Occ side = face_of_type(cylinder, OCC_CYLINDER, &face);
    REQUIRE(side);
    Occ *around;
    int found = subs(side, OCC_EDGE, &around), drawn = 0;
    for (int i = 0; i < found; i++) {
        V *points;
        if (occ_edge_points(around[i], side, 1, &points) > 0) drawn++;
        Occ meet[4];
        int at = occ_faces_at(cylinder, around[i], meet);
        REQUIRE(occ_edge_info(around[i], &info));
        CHECK_INT(at, info.type == OCC_LINE ? 1 : 2);
    }
    CHECK_INT(drawn, 2);

    // The tip of a cone is an edge of no length: not listed, but described when met.
    Occ cone = occ_cone(3, 0, 3);
    n = subs(cone, OCC_EDGE, &edges);
    CHECK_INT(n, 2);
    CHECK_INT(subs(cone, OCC_FACE, &faces), 2);
    CHECK_INT(occ_kind(edges[0]), OCC_EDGE);
    CHECK(!occ_edge_info(cylinder, &info));
    CHECK(!occ_edge_info(nullptr, &info));
}

TEST(order_and_keys) {
    Occ box = occ_box((V){0, 0, 0}, (V){1, 1, 1});
    Occ *first, *again;
    REQUIRE(subs(box, OCC_EDGE, &first) == 12);
    REQUIRE(subs(box, OCC_EDGE, &again) == 12);
    for (int i = 0; i < 12; i++) {
        CHECK(occ_same(first[i], again[i]));
        CHECK_INT(occ_key(first[i]), occ_key(again[i]));
        CHECK(occ_reversed(first[i]) == occ_reversed(again[i]));
        for (int k = 0; k < i; k++) CHECK(!occ_same(first[i], first[k]));
    }
    // Two copies of one shape have their own sub-shapes.
    Occ pair = occ_compound((Occ[]){box, occ_moved(box, shift(2, 0, 0))}, 2);
    CHECK_INT(subs(pair, OCC_FACE, &first), 12);
    CHECK(occ_partner(first[0], first[6]));
    Occ twice = occ_compound((Occ[]){box, box}, 2);
    CHECK_INT(subs(twice, OCC_FACE, &first), 6);
    CHECK_INT(subs(twice, OCC_SOLID, &first), 1);
    CHECK_INT(subs(nullptr, OCC_FACE, &first), 0);
}

TEST(rays_points_and_distances) {
    Occ block =
        occ_cut(occ_box((V){0, 0, 0}, (V){20, 20, 10}), (Occ[]){occ_moved(occ_cylinder(3, 20), shift(10, 10, -1))}, 1);
    REQUIRE(block);
    OccRays *rays = occ_rays(block);
    REQUIRE(rays);
    OccHit hit, other;
    CHECK(occ_rays_first(rays, (V){5, 5, 30}, (V){0, 0, -1}, 100, &hit));
    NEAR(hit.distance, 20, 1e-9);
    OccPoint p;
    CHECK(occ_face_at(hit.face, hit.u, hit.v, &p));
    NEAR(p.at.x, 5, 1e-9);
    NEAR(p.at.z, 10, 1e-9);
    NEAR(p.normal.z, 1, 1e-12);
    CHECK(occ_rays_first(rays, (V){7, 7, 30}, (V){0, 0, -5}, 100, &other)); // the direction's length does not matter
    NEAR(other.distance, 20, 1e-9);
    CHECK(occ_same(hit.face, other.face));
    CHECK(hit.face == other.face);
    CHECK(!occ_rays_first(rays, (V){5, 5, 30}, (V){0, 0, -1}, 19, &hit));
    CHECK(!occ_rays_first(rays, (V){5, 5, 30}, (V){0, 0, 1}, 100, &hit));
    CHECK(!occ_rays_first(rays, (V){10, 10, 30}, (V){0, 0, -1}, 100, &hit)); // down the hole
    CHECK(occ_rays_first(rays, (V){10, 10, 5}, (V){1, 0, 0}, 100, &hit));
    NEAR(hit.distance, 3, 1e-9);
    // Starting on a face, that face is passed over.
    CHECK(occ_rays_first(rays, (V){5, 5, 10}, (V){0, 0, -1}, 100, &hit));
    NEAR(hit.distance, 10, 1e-9);
    CHECK(!occ_rays_first(rays, (V){0, 0, 0}, (V){0, 0, 0}, 100, &hit));
    CHECK(strstr(occ_error(), "zero"));

    OccInside *inside = occ_inside(block);
    REQUIRE(inside);
    CHECK(occ_inside_has(inside, (V){5, 5, 5}));
    CHECK(!occ_inside_has(inside, (V){10, 10, 5}));
    CHECK(!occ_inside_has(inside, (V){30, 5, 5}));
    CHECK(!occ_inside_has(inside, (V){5, 5, 10})); // on the surface is not inside
    CHECK(!occ_inside_has(inside, (V){NAN, 0, 0}));
    CHECK(!occ_inside_has(occ_inside(occ_line((V){0, 0, 0}, (V){1, 0, 0})), (V){0, 0, 0}));

    V a, b;
    Occ one = occ_box((V){0, 0, 0}, (V){1, 1, 1}), two = occ_box((V){4, 0, 0}, (V){1, 1, 1});
    NEAR(occ_distance(one, two, &a, &b), 3, 1e-9);
    NEAR(a.x, 1, 1e-9);
    NEAR(b.x, 4, 1e-9);
    NEAR(occ_distance(one, occ_box((V){1, 0, 0}, (V){1, 1, 1}), nullptr, nullptr), 0, 1e-9);
    NEAR(occ_distance(block, occ_moved(occ_cylinder(1, 2), shift(10, 10, 4)), nullptr, nullptr), 2, 1e-7);
    CHECK(occ_distance(one, occ_join(nullptr, 0), nullptr, nullptr) < 0);
    CHECK(occ_distance(one, nullptr, nullptr, nullptr) < 0);
}

typedef struct Edge {
    uint32_t a, b;
} Edge;

static int by_ends(const void *x, const void *y) {
    const Edge *a = x, *b = y;
    return a->a != b->a ? (a->a < b->a ? -1 : 1) : a->b < b->b ? -1 : a->b > b->b;
}

// Closed: after joining points that lie together, every edge of a triangle is walked once each way.
static bool watertight(const OccMesh *mesh) {
    uint32_t *same = calloc(mesh->point_count, sizeof *same);
    for (size_t i = 0; i < mesh->point_count; i++) {
        same[i] = (uint32_t)i;
        for (size_t k = 0; k < i; k++) {
            V d = {mesh->points[i].x - mesh->points[k].x, mesh->points[i].y - mesh->points[k].y,
                   mesh->points[i].z - mesh->points[k].z};
            if (dot(d, d) < 1e-12) {
                same[i] = same[k];
                break;
            }
        }
    }
    size_t count = 0;
    Edge *forward = calloc(mesh->triangle_count * 3, sizeof *forward),
         *backward = calloc(mesh->triangle_count * 3, sizeof *backward);
    for (size_t t = 0; t < mesh->triangle_count; t++) {
        for (int i = 0; i < 3; i++) {
            uint32_t a = same[mesh->corners[t][i]], b = same[mesh->corners[t][(i + 1) % 3]];
            if (a == b) continue;
            forward[count] = (Edge){a, b};
            backward[count++] = (Edge){b, a};
        }
    }
    qsort(forward, count, sizeof *forward, by_ends);
    qsort(backward, count, sizeof *backward, by_ends);
    bool closed = count > 0 && memcmp(forward, backward, count * sizeof *forward) == 0;
    free(same);
    free(forward);
    free(backward);
    return closed;
}

static double enclosed(const OccMesh *mesh) {
    double six = 0;
    for (size_t t = 0; t < mesh->triangle_count; t++) {
        V a = mesh->points[mesh->corners[t][0]], b = mesh->points[mesh->corners[t][1]],
          c = mesh->points[mesh->corners[t][2]];
        six += a.x * (b.y * c.z - b.z * c.y) + a.y * (b.z * c.x - b.x * c.z) + a.z * (b.x * c.y - b.y * c.x);
    }
    return six / 6;
}

TEST(triangles) {
    OccMesh mesh;
    Occ box = occ_box((V){0, 0, 0}, (V){1, 2, 3});
    REQUIRE(occ_mesh(box, 0.01, true, 0.1, &mesh));
    CHECK_INT(mesh.triangle_count, 12);
    CHECK_INT(mesh.point_count, 24); // points are per face
    CHECK(watertight(&mesh));
    NEAR(enclosed(&mesh), 6, 1e-9);
    for (size_t t = 0; t < mesh.triangle_count; t++) CHECK(mesh.face[t] < 6);

    Occ part = occ_cut(occ_box((V){-10, -10, 0}, (V){20, 20, 8}), (Occ[]){occ_cylinder(5, 20)}, 1);
    part = occ_moved(part, (Mat){{{0, -1, 0, 3}, {1, 0, 0, 4}, {0, 0, 1, 5}}});
    REQUIRE(occ_mesh(part, 0.01, false, 0.1, &mesh));
    CHECK(watertight(&mesh));
    NEAR(enclosed(&mesh), occ_volume(part), occ_volume(part) * 1e-3);
    double low = 1e9;
    for (size_t i = 0; i < mesh.point_count; i++) low = fmin(low, mesh.points[i].z);
    NEAR(low, 5, 1e-9); // the place is applied

    Occ inside_out = occ_transformed(box, (Mat){{{-1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}}});
    REQUIRE(occ_mesh(inside_out, 0.01, true, 0.1, &mesh));
    NEAR(enclosed(&mesh), 6, 1e-9);

    Occ ball = occ_sphere(10);
    REQUIRE(occ_mesh(ball, 0.05, false, 0.2, &mesh));
    const size_t coarse = mesh.triangle_count;
    CHECK(watertight(&mesh));
    NEAR(enclosed(&mesh), occ_volume(ball), occ_volume(ball) * 0.02);
    occ_clean(ball);
    REQUIRE(occ_mesh(ball, 0.005, false, 0.05, &mesh));
    CHECK(mesh.triangle_count > 2 * coarse);

    V *points;
    uint32_t *starts;
    REQUIRE(occ_mesh(box, 0.01, true, 0.1, &mesh));
    int lines = occ_mesh_lines(box, &points, &starts);
    CHECK_INT(lines, 12);
    CHECK_INT(starts[0], 0);
    CHECK_INT(starts[lines], 24);
    Occ can = occ_cylinder(3, 4);
    REQUIRE(occ_mesh(can, 0.01, false, 0.2, &mesh));
    CHECK_INT(occ_mesh_lines(can, &points, &starts), 2); // two circles; the seam is not drawn
    Occ path = occ_wire((Occ[]){occ_line((V){0, 0, 0}, (V){5, 0, 0})}, 1);
    CHECK_INT(occ_mesh_lines(path, &points, &starts), 1);
    CHECK_INT(starts[1], 2);

    REQUIRE(occ_mesh(occ_join(nullptr, 0), 0.01, true, 0.1, &mesh));
    CHECK_INT(mesh.triangle_count, 0);
    CHECK_INT(occ_mesh_lines(occ_join(nullptr, 0), &points, &starts), 0);
    CHECK(!occ_mesh(box, 0, true, 0.1, &mesh));
    CHECK(!occ_mesh(box, 0.1, true, NAN, &mesh));
    CHECK(!occ_mesh(nullptr, 0.1, true, 0.1, &mesh));
}

// The recorded STL numbers, at the worker's tolerances, on every recorded shape. They are from OpenCASCADE 7.9.3; other
// versions, and other processors, make a few triangles more or less of a curved face.
TEST(recorded_triangle_counts) {
    Arena *a = arena_new();
    const Str cases = golden(a, "cad/cases");
    StrList names = {};
    REQUIRE(list_dir(a, cases, &names, nullptr) && names.len);
    int compared = 0;
    for (size_t i = 0; i < names.len; i++) {
        static char context[256];
        snprintf(context, sizeof context, "%s", str_c(a, names.items[i]));
        test_context = context;
        Str folder = str_fmt(a, "%.*s/%s/model", STR_ARG(cases), context), text;
        Str brep = str_fmt(a, "%.*s/shape.brep", STR_ARG(folder));
        Str stats = str_fmt(a, "%.*s/stl.json", STR_ARG(folder));
        Err err = {};
        Json file;
        if (!file_read(a, stats, SIZE_MAX, &text, &err) || !json_parse(a, text, &file, &err)) continue;
        int64_t want = 0;
        const Json *stl = json_get(&file, "part.stl");
        if (!stl || !json_i64(json_get(stl, "triangles"), &want)) continue;
        Occ shape = occ_read_brep(brep.ptr);
        CHECK(shape);
        if (!shape) continue;
        OccMesh mesh;
        occ_clean(shape);
        CHECK(occ_mesh(shape, 0.01, true, 0.1, &mesh));
        if (llabs((int64_t)mesh.triangle_count - want) <= want / 100) want = mesh.triangle_count;
        CHECK_INT(mesh.triangle_count, want);
        compared++;
    }
    test_context = "recorded_triangle_counts";
    CHECK(compared > 40);
    arena_free(a);
}

TEST_MAIN
