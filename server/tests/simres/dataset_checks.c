// The data set functions on their own.
#include "simres/simres.h"
#include "test.h"

static Dataset tet(Arena *a) {
    Dataset d = {};
    for (int i = 0; i < 4; i++) list_push(a, &d.points, (P3){{i == 1, i == 2, i == 3}});
    list_push(a, &d.cell_types, (uint8_t)CELL_TETRA);
    list_push(a, &d.cell_offsets, (size_t)0);
    list_push(a, &d.cell_offsets, (size_t)4);
    for (uint32_t i = 0; i < 4; i++) list_push(a, &d.connectivity, i);
    Array t = {S("T"), 1, {}};
    for (int i = 1; i <= 4; i++) list_push(a, &t.values, (double)i);
    Step step = {};
    list_push(a, &step.point_data, t);
    list_push(a, &d.steps, step);
    return d;
}

static Str refusal(Arena *a, const Dataset *d) {
    Err err = {};
    if (dataset_validate(a, d, &err)) return S("");
    CHECK_INT(err.kind, SIMRES_INVALID);
    return err.msg;
}

TEST(validate) {
    Arena *a = arena_new();
    Dataset d = tet(a);
    CHECK_STR(refusal(a, &d), S(""));
    d.connectivity.items[3] = 9;
    CHECK_STR(refusal(a, &d), S("the result is not valid: a cell uses point 9, but there are only 4 points"));
    d = tet(a);
    d.steps.items[0].point_data.items[0].values.len--;
    CHECK_STR(refusal(a, &d), S("the result is not valid: array `T` has 3 values for 4 points with 1 components"));
    d = tet(a);
    d.steps.items[0].point_data.items[0].components = SIZE_MAX / 2;
    CHECK(refusal(a, &d).len > 0);
    d = tet(a);
    d.steps.len = 0;
    CHECK_STR(refusal(a, &d), S("the result is not valid: no time step"));
    d = tet(a);
    d.cell_offsets.items[1] = 3;
    CHECK_STR(refusal(a, &d), S("the result is not valid: the cell offsets do not match the connectivity"));
    d = tet(a);
    d.cell_offsets.len = 1;
    CHECK_STR(refusal(a, &d), S("the result is not valid: 1 cell types but 1 offsets (need one more than the cells, "
                                "starting at 0)"));
    d = tet(a);
    list_push(a, &d.polyhedra, (Polyhedron){0, {}});
    CHECK_STR(refusal(a, &d), S("the result is not valid: faces are given for cell 0, which is not a polyhedron"));
    d.cell_types.items[0] = CELL_POLYHEDRON;
    U32List face = {};
    list_push(a, &face, 7U);
    list_push(a, &d.polyhedra.items[0].faces, face);
    CHECK_STR(refusal(a, &d), S("the result is not valid: a face of cell 0 uses point 7, but there are only 4 points"));
    arena_free(a);
}

TEST(lookups) {
    Arena *a = arena_new();
    Dataset d = tet(a);
    size_t count;
    CHECK_INT(dataset_cells(&d), 1);
    CHECK_INT(dataset_cell(&d, 0, &count)[3], 3);
    CHECK_INT(count, 4);
    CHECK(dataset_point_array(&d, 0, S("T")) != nullptr);
    CHECK(dataset_point_array(&d, 1, S("T")) == nullptr);
    CHECK(dataset_cell_array(&d, 0, S("T")) == nullptr);
    StrList names = {};
    dataset_array_names(a, &d, &names);
    REQUIRE(names.len == 1);
    CHECK_STR(names.items[0], S("T (1)"));
    CHECK_INT(cell_corners(CELL_QUADRATIC_HEXAHEDRON), 8);
    CHECK_INT(cell_corners(CELL_POLYGON), -1);
    CHECK_INT(cell_dimension(CELL_POLYHEDRON), 3);
    CHECK_INT(cell_dimension(CELL_POLY_VERTEX), 0);
    CHECK_INT(cell_dimension(99), -1);
    arena_free(a);
}

TEST(concat) {
    Arena *a = arena_new();
    Dataset parts[2] = {tet(a), tet(a)}, out = {};
    parts[1].steps.items[0].time = 1;
    Err err = {};
    REQUIRE(dataset_concat_steps(a, parts, 2, &out, &err));
    CHECK_INT(out.steps.len, 2);
    CHECK(out.steps.items[1].time == 1.0);
    list_push(a, &parts[1].points, (P3){{2, 2, 2}});
    CHECK(!dataset_concat_steps(a, parts, 2, &out, &err));
    CHECK_STR(err.msg, S("the result is not valid: step 1 has 5 points and 1 cells, but the first step has 4 and 1: a "
                         "series must keep one mesh"));
    arena_free(a);
}

TEST_MAIN
