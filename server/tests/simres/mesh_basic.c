// Surface, line strips, point values and the scalar math, on data sets built here.
#include "_convert_data.c"
#include "test.h"
#include <math.h>

static const double CUBE[8][3] = {{0, 0, 0}, {1, 0, 0}, {1, 1, 0}, {0, 1, 0},
                                  {0, 0, 1}, {1, 0, 1}, {1, 1, 1}, {0, 1, 1}};

static double area(const Dataset *d, const Surface *s) {
    double sum = 0;
    for (size_t i = 0; i < s->triangles.len; i++) {
        const double *p = d->points.items[s->triangles.items[i].v[0]].v;
        const double *q = d->points.items[s->triangles.items[i].v[1]].v;
        const double *r = d->points.items[s->triangles.items[i].v[2]].v;
        double u[3], v[3];
        for (int k = 0; k < 3; k++) u[k] = q[k] - p[k], v[k] = r[k] - p[k];
        double c[3] = {u[1] * v[2] - u[2] * v[1], u[2] * v[0] - u[0] * v[2], u[0] * v[1] - u[1] * v[0]};
        sum += 0.5 * sqrt(c[0] * c[0] + c[1] * c[1] + c[2] * c[2]);
    }
    return sum;
}

static Surface surface_of(Arena *a, const Dataset *d) {
    Surface s;
    boundary_surface(a, d, &s);
    CHECK_INT(s.cells.len, s.triangles.len);
    return s;
}

TEST(solids_show_their_outer_faces) {
    Arena *a = arena_new();
    const Cell hex = {CELL_HEXAHEDRON, 8, {0, 1, 2, 3, 4, 5, 6, 7}};
    Dataset d = data_mesh(a, CUBE, 8, &hex, 1);
    Surface s = surface_of(a, &d);
    CHECK_INT(s.triangles.len, 12);
    CHECK(fabs(area(&d, &s) - 6.0) < 1e-12);
    const Cell voxel = {CELL_VOXEL, 8, {0, 1, 3, 2, 4, 5, 7, 6}};
    d = data_mesh(a, CUBE, 8, &voxel, 1);
    s = surface_of(a, &d);
    CHECK_INT(s.triangles.len, 12);
    CHECK(fabs(area(&d, &s) - 6.0) < 1e-12);
    const size_t two[3] = {2, 1, 1};
    const double size[3] = {2, 1, 1};
    d = data_box(a, two, size, false);
    s = surface_of(a, &d);
    CHECK_INT(s.triangles.len, 20);
    CHECK(fabs(area(&d, &s) - 10.0) < 1e-12);
    d = data_box(a, two, size, true);
    s = surface_of(a, &d);
    CHECK(fabs(area(&d, &s) - 10.0) < 1e-12);
    arena_free(a);
}

TEST(a_patch_on_a_solid_face_is_not_drawn_twice) {
    Arena *a = arena_new();
    const Cell cells[] = {{CELL_HEXAHEDRON, 8, {0, 1, 2, 3, 4, 5, 6, 7}},
                          {CELL_QUAD, 4, {0, 3, 2, 1}},
                          {CELL_PIXEL, 4, {4, 5, 7, 6}},
                          {CELL_TRIANGLE_STRIP, 5, {0, 1, 2, 4, 6}},
                          {CELL_POLYGON, 5, {0, 1, 2, 3, 7}}};
    Dataset d = data_mesh(a, CUBE, 8, cells, COUNT_OF(cells));
    Surface s = surface_of(a, &d);
    size_t per_cell[5] = {};
    for (size_t i = 0; i < s.cells.len; i++) per_cell[s.cells.items[i]]++;
    CHECK_INT(per_cell[0], 12);
    CHECK_INT(per_cell[1], 0);
    CHECK_INT(per_cell[2], 0);
    CHECK_INT(per_cell[3], 3);
    CHECK_INT(per_cell[4], 3);
    arena_free(a);
}

// A prism over a pentagon, given by its faces, so the large-face table is used; twice, stacked, sharing a pentagon.
TEST(polyhedra_with_large_faces) {
    Arena *a = arena_new();
    Dataset d = data_new(a);
    for (int z = 0; z < 3; z++)
        for (int i = 0; i < 5; i++) data_point(a, &d, cos(i * 1.2566370614359172), sin(i * 1.2566370614359172), z);
    for (uint32_t c = 0; c < 2; c++) {
        uint32_t ids[10];
        for (uint32_t i = 0; i < 10; i++) ids[i] = c * 5 + i;
        data_cell(a, &d, CELL_POLYHEDRON, ids, 10);
        Polyhedron p = {.cell = c};
        U32List bottom = {}, top = {};
        for (uint32_t i = 0; i < 5; i++) {
            list_push(a, &bottom, c * 5 + 4 - i);
            list_push(a, &top, c * 5 + 5 + (i + 2) % 5);
        }
        list_push(a, &p.faces, bottom);
        list_push(a, &p.faces, top);
        for (uint32_t i = 0; i < 5; i++) {
            U32List side = {};
            list_push(a, &side, c * 5 + i);
            list_push(a, &side, c * 5 + (i + 1) % 5);
            list_push(a, &side, c * 5 + 5 + (i + 1) % 5);
            list_push(a, &side, c * 5 + 5 + i);
            list_push(a, &p.faces, side);
        }
        list_push(a, &p.faces, (U32List){}); // an empty face draws nothing
        list_push(a, &d.polyhedra, p);
    }
    Surface s = surface_of(a, &d);
    CHECK_INT(s.triangles.len, 3 + 3 + 10 + 10);
    Section cut;
    plane_section(a, &d, (CutPlane){{{0, 0, 0.5}}, {{0, 0, 1}}}, &cut);
    CHECK_INT(cut.skipped_cells, 2);
    CHECK_INT(cut.triangles.len, 0);
    arena_free(a);
}

TEST(degenerate_cells) {
    Arena *a = arena_new();
    const Cell cells[] = {{CELL_TETRA, 4, {0, 0, 0, 0}},
                          {CELL_TETRA, 2, {0, 1}},
                          {CELL_HEXAHEDRON, 3, {0, 1, 2}},
                          {CELL_HEXAHEDRON, 8, {0, 1, 2, 3, 0, 1, 2, 3}},
                          {CELL_TRIANGLE, 3, {5, 5, 6}},
                          {CELL_QUAD, 2, {5, 6}},
                          {CELL_PIXEL, 1, {5}},
                          {CELL_POLYGON, 0, {}},
                          {CELL_TRIANGLE_STRIP, 1, {5}},
                          {CELL_LINE, 1, {5}},
                          {CELL_POLY_LINE, 0, {}},
                          {CELL_POLYHEDRON, 3, {0, 1, 2}},
                          {99, 3, {0, 1, 2}},
                          {CELL_VERTEX, 1, {7}}};
    Dataset d = data_mesh(a, CUBE, 8, cells, COUNT_OF(cells));
    Surface s = surface_of(a, &d);
    for (size_t i = 0; i < s.triangles.len; i++) {
        Tri t = s.triangles.items[i];
        CHECK(t.v[0] != t.v[1] && t.v[1] != t.v[2] && t.v[0] != t.v[2]);
    }
    U32Lists strips;
    line_strips(a, &d, &strips);
    CHECK_INT(strips.len, 0);
    Section cut;
    plane_section(a, &d, (CutPlane){{{0, 0, 0.5}}, {{0, 0, 1}}}, &cut);
    CHECK_INT(cut.interp.len, cut.positions.len);
    StreamlineList lines;
    P3List v = {};
    for (size_t i = 0; i < d.points.len; i++) list_push(a, &v, (P3){{1, 0, 0}});
    StreamOptions o = {.max_steps = 100, .step_fraction = 0.3, .both_directions = true};
    list_push(a, &o.seeds, (P3){{0.5, 0.25, 0.25}});
    streamlines(a, &d, &v, &o, &lines);
    arena_free(a);
}

TEST(an_empty_data_set) {
    Arena *a = arena_new();
    Dataset d = data_new(a);
    Surface s = surface_of(a, &d);
    CHECK_INT(s.triangles.len, 0);
    U32Lists strips;
    line_strips(a, &d, &strips);
    CHECK_INT(strips.len, 0);
    Array in = {.name = S("v"), .components = 3}, out;
    cell_to_point(a, &d, &in, &out);
    CHECK_INT(out.values.len, 0);
    Section cut;
    plane_section(a, &d, (CutPlane){{{0, 0, 0}}, {{0, 0, 1}}}, &cut);
    CHECK_INT(cut.triangles.len, 0);
    StreamlineList lines;
    P3List v = {};
    StreamOptions o = {.max_steps = 10, .step_fraction = 0.3};
    streamlines(a, &d, &v, &o, &lines);
    CHECK_INT(lines.len, 0);
    arena_free(a);
}

static void check_strip(const U32List *s, const uint32_t *want, size_t n) {
    CHECK_INT(s->len, n);
    for (size_t i = 0; i < MIN(s->len, n); i++) CHECK_INT(s->items[i], want[i]);
}

TEST(lines_join_end_to_end) {
    Arena *a = arena_new();
    const Cell cells[] = {{CELL_LINE, 2, {0, 1}},
                          {CELL_LINE, 2, {2, 1}},
                          {CELL_LINE, 2, {2, 3}},
                          {CELL_QUADRATIC_EDGE, 3, {5, 6, 7}},
                          {CELL_POLY_LINE, 3, {4, 7, 0}}};
    Dataset d = data_mesh(a, CUBE, 8, cells, 4);
    U32Lists strips;
    line_strips(a, &d, &strips);
    REQUIRE(strips.len == 2);
    check_strip(&strips.items[0], (uint32_t[]){0, 1, 2, 3}, 4);
    check_strip(&strips.items[1], (uint32_t[]){5, 6}, 2);
    // The fifth line continues the first one at its head.
    d = data_mesh(a, CUBE, 8, cells, 5);
    line_strips(a, &d, &strips);
    REQUIRE(strips.len == 2);
    check_strip(&strips.items[0], (uint32_t[]){4, 7, 0, 1, 2, 3}, 6);
    arena_free(a);
}

TEST(a_very_long_line_needs_no_recursion) {
    Arena *a = arena_new();
    Dataset d = data_new(a);
    enum { N = 300000 };
    for (uint32_t i = 0; i <= N; i++) data_point(a, &d, i, 0, 0);
    for (uint32_t i = N; i > 0; i--) data_cell(a, &d, CELL_LINE, (uint32_t[]){i - 1, i}, 2);
    U32Lists strips;
    line_strips(a, &d, &strips);
    REQUIRE(strips.len == 1);
    CHECK_INT(strips.items[0].len, N + 1);
    CHECK_INT(strips.items[0].items[0], 0);
    CHECK_INT(strips.items[0].items[N], N);
    arena_free(a);
}

TEST(a_huge_component_count_gives_no_values) {
    Arena *a = arena_new();
    Dataset d = data_new(a);
    data_point(a, &d, 0, 0, 0);
    data_point(a, &d, 1, 0, 0);
    Array in = {.name = S("huge"), .components = SIZE_MAX / 2 + 1}, out;
    cell_to_point(a, &d, &in, &out);
    CHECK_INT(out.values.len, 0);
    F64List v;
    Err err = {};
    CHECK(array_scalar(a, &out, (Component){COMP_MAGNITUDE, 0}, &v, &err));
    CHECK_INT(v.len, 0);
    arena_free(a);
}

TEST(component_errors) {
    Arena *a = arena_new();
    Array v = {.name = S("u"), .components = 3}, two = {.name = S("w"), .components = 2};
    F64List out;
    Err err = {};
    CHECK(!array_scalar(a, &v, (Component){COMP_INDEX, 3}, &out, &err));
    CHECK_INT(err.kind, SIMRES_REQUEST);
    CHECK_STR(err.msg, S("`u` has 3 components, so component 3 does not exist"));
    CHECK(!array_scalar(a, &two, (Component){COMP_AUTO, 0}, &out, &err));
    CHECK_STR(err.msg, S("`w` has 2 components, so pick one with `Index(i)` or `Magnitude`"));
    CHECK(!array_scalar(a, &v, (Component){COMP_VON_MISES, 0}, &out, &err));
    CHECK_STR(err.msg,
              S("`u` has 3 components, but this needs a symmetric tensor (6 components) or a full tensor (9)"));
    CHECK(!array_scalar(a, &v, (Component){COMP_MIN_PRINCIPAL, 0}, &out, nullptr));
    arena_free(a);
}

TEST_MAIN
