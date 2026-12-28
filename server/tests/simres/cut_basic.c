// Sections and streamlines on data sets built here, with coordinates that are not numbers.
#include "_convert_data.c"
#include "test.h"
#include <math.h>

TEST(a_section_has_the_area_of_the_box) {
    Arena *a = arena_new();
    const size_t n[3] = {4, 3, 2};
    const double size[3] = {2, 1, 1};
    for (int tets = 0; tets < 2; tets++) {
        Dataset d = data_box(a, n, size, tets);
        Section s;
        plane_section(a, &d, (CutPlane){{{0, 0, 0.3}}, {{0, 0, 5}}}, &s);
        double sum = 0;
        for (size_t i = 0; i < s.triangles.len; i++) {
            const double *p = s.positions.items[s.triangles.items[i].v[0]].v;
            const double *q = s.positions.items[s.triangles.items[i].v[1]].v;
            const double *r = s.positions.items[s.triangles.items[i].v[2]].v;
            double z = (q[0] - p[0]) * (r[1] - p[1]) - (q[1] - p[1]) * (r[0] - p[0]);
            CHECK(z > 0);
            sum += 0.5 * z;
        }
        CHECK(fabs(sum - 2.0) < 1e-9);
    }
    arena_free(a);
}

static bool all_finite(const P3 *p, size_t n) {
    for (size_t i = 0; i < n; i++)
        for (int k = 0; k < 3; k++)
            if (!isfinite(p[i].v[k])) return false;
    return true;
}

TEST(nan_and_infinite_coordinates) {
    Arena *a = arena_new();
    const size_t n[3] = {4, 4, 4};
    const double size[3] = {1, 1, 1}, bad[] = {NAN, INFINITY, -INFINITY, 1e308};
    for (size_t which = 0; which < COUNT_OF(bad); which++) {
        Dataset d = data_box(a, n, size, false);
        d.points.items[31].v[0] = bad[which];
        d.points.items[62].v[2] = bad[which];
        Surface surface;
        boundary_surface(a, &d, &surface);
        CHECK_INT(surface.triangles.len, 6 * 16 * 2);
        Section s;
        plane_section(a, &d, (CutPlane){{{0, 0, 0.3}}, {{0, 0, 1}}}, &s);
        CHECK(s.triangles.len > 0);
        if (which < 3) CHECK(all_finite(s.positions.items, s.positions.len));
        plane_section(a, &d, (CutPlane){{{bad[which], 0, 0}}, {{0, 0, 1}}}, &s);
        plane_section(a, &d, (CutPlane){{{0, 0, 0}}, {{0, bad[which], 1}}}, &s);
        CHECK_INT(s.triangles.len, 0);

        P3List v = {};
        for (size_t i = 0; i < d.points.len; i++) list_push(a, &v, (P3){{1, 0.1, 0}});
        StreamOptions o = {.max_steps = 1000, .step_fraction = 0.3, .both_directions = true};
        seeds_on_line(a, (P3){{0.1, 0.1, 0.9}}, (P3){{0.1, 0.9, 0.9}}, 5, &o.seeds);
        list_push(a, &o.seeds, (P3){{bad[which], 0, 0}});
        StreamlineList lines;
        streamlines(a, &d, &v, &o, &lines);
        CHECK(lines.len > 0);
        for (size_t i = 0; i < lines.len; i++)
            CHECK(all_finite(lines.items[i].points.items, lines.items[i].points.len));
        v.items[3].v[1] = bad[which];
        streamlines(a, &d, &v, &o, &lines);
        if (which >= 1) CHECK_INT(lines.len, 0); // an infinite or overflowing speed
    }
    // Every coordinate unusable.
    Dataset d = data_box(a, n, size, true);
    for (size_t i = 0; i < d.points.len; i++) d.points.items[i] = (P3){{NAN, NAN, NAN}};
    Section s;
    plane_section(a, &d, (CutPlane){{{0, 0, 0}}, {{0, 0, 1}}}, &s);
    CHECK_INT(s.triangles.len, 0);
    P3List v = {};
    for (size_t i = 0; i < d.points.len; i++) list_push(a, &v, (P3){{1, 0, 0}});
    StreamOptions o = {.max_steps = 10, .step_fraction = 0.3};
    list_push(a, &o.seeds, (P3){{0, 0, 0}});
    StreamlineList lines;
    streamlines(a, &d, &v, &o, &lines);
    CHECK_INT(lines.len, 0);
    arena_free(a);
}

TEST(seeds) {
    Arena *a = arena_new();
    P3List s;
    seeds_on_line(a, (P3){{0, 0, 0}}, (P3){{1, 2, 0}}, 0, &s);
    CHECK_INT(s.len, 0);
    seeds_on_line(a, (P3){{0, 0, 0}}, (P3){{1, 2, 0}}, 1, &s);
    REQUIRE(s.len == 1);
    CHECK(s.items[0].v[0] == 0.5 && s.items[0].v[1] == 1.0);
    seeds_on_line(a, (P3){{0, 0, 0}}, (P3){{1, 2, 0}}, 3, &s);
    REQUIRE(s.len == 3);
    CHECK(s.items[1].v[1] == 1.0 && s.items[2].v[0] == 1.0);
    arena_free(a);
}

TEST_MAIN
