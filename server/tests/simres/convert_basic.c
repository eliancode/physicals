// The conversion of data sets built here.
#include "_convert_data.c"
#include "test.h"
#include <math.h>

// Two unit hexahedra along x with a temperature, a displacement and a stress per point, over three steps.
static Dataset bar(Arena *a) {
    const size_t n[3] = {2, 1, 1};
    const double size[3] = {2, 1, 1};
    Dataset d = data_box(a, n, size, false);
    d.steps.len = 0;
    for (int s = 0; s < 3; s++) {
        Step step = {.time = s * 0.5};
        double t[12], u[36], st[72] = {}, rho[2] = {1, 3};
        for (int i = 0; i < 12; i++) {
            t[i] = d.points.items[i].v[0] * 10 + s;
            u[i * 3] = u[i * 3 + 1] = 0;
            u[i * 3 + 2] = -0.01 * d.points.items[i].v[0] * s;
            st[i * 6] = s;
        }
        data_array(a, &step.point_data, "T", 1, t, 12);
        data_array(a, &step.point_data, "DISP", 3, u, 36);
        data_array(a, &step.point_data, "S", 6, st, 72);
        data_array(a, &step.cell_data, "rho", 1, rho, 2);
        list_push(a, &d.steps, step);
    }
    return d;
}

static void field(Arena *a, ConvertRequest *r, const char *name, ComponentKind kind) {
    list_push(a, &r->fields, (FieldRequest){.array = str_from(name), .component = {kind, 0}, .factor = 1});
}

TEST(fields_and_displacement_on_the_surface) {
    Arena *a = arena_new();
    Dataset d = bar(a);
    ConvertRequest r = convert_request(S("bar.vtu"));
    field(a, &r, "T", COMP_AUTO);
    field(a, &r, "S", COMP_VON_MISES);
    r.fields.items[1].unit = S("MPa");
    r.deform = S("DISP");
    SimResult out;
    Err err = {};
    REQUIRE(simres_from_dataset(a, &d, &r, &out, &err));
    REQUIRE(out.times.len == 3 && out.objects.len == 1 && out.fields.len == 2);
    const Object *o = &out.objects.items[0];
    CHECK_INT(o->role, ROLE_PART);
    CHECK_INT(o->triangles.len, 60);
    CHECK_INT(o->positions.len, 36);
    CHECK_INT(o->displacement.len, 3);
    CHECK_STR(out.fields.items[1].name, S("S (von Mises)"));
    CHECK_STR(out.fields.items[1].unit, S("MPa"));
    CHECK(out.fields.items[0].range.v[0] == 0 && out.fields.items[0].range.v[1] == 22);
    CHECK(fabs(simres_max_displacement(&out) - 0.04) < 1e-6);
    arena_free(a);
}

TEST(cell_values_and_unknown_arrays) {
    Arena *a = arena_new();
    Dataset d = bar(a);
    ConvertRequest r = convert_request(S("bar.vtu"));
    field(a, &r, "RHO", COMP_AUTO);
    SimResult out;
    Err err = {};
    REQUIRE(simres_from_dataset(a, &d, &r, &out, &err));
    CHECK(out.fields.items[0].range.v[0] == 1 && out.fields.items[0].range.v[1] == 3);
    r.fields.items[0].array = S("pressure");
    CHECK(!simres_from_dataset(a, &d, &r, &out, &err));
    CHECK_INT(err.kind, SIMRES_REQUEST);
    CHECK_STR(err.msg, S("the result has no array `pressure`. It has: T (1), DISP (3), S (6), rho (1)"));
    r.fields.len = 0;
    r.deform = S("T");
    CHECK(!simres_from_dataset(a, &d, &r, &out, &err));
    CHECK_STR(err.msg, S("`T` has 1 components; a displacement or velocity needs 3"));
    arena_free(a);
}

TEST(sections_thinning_and_automatic_fields) {
    Arena *a = arena_new();
    Dataset d = bar(a);
    ConvertRequest r = convert_request(S("bar.vtu"));
    r.surface = false;
    r.max_steps = 2;
    list_push(a, &r.sections, (CutPlane){{{0.5, 0, 0}}, {{1, 0, 0}}});
    list_push(a, &r.sections, (CutPlane){{{9, 0, 0}}, {{1, 0, 0}}});
    SimResult out;
    Err err = {};
    REQUIRE(simres_from_dataset(a, &d, &r, &out, &err));
    CHECK_INT(out.objects.len, 1);
    CHECK_INT(out.times.len, 2);
    REQUIRE(out.notes.len == 2);
    CHECK_STR(out.notes.items[0], S("Section 2 does not cut the mesh."));
    CHECK_STR(out.notes.items[1], S("Showing 2 of 3 steps, evenly spaced, with the first and the last."));
    REQUIRE(out.fields.len == 4);
    CHECK_STR(out.fields.items[0].label, S("T"));
    CHECK_STR(out.fields.items[1].label, S("DISP (magnitude)"));
    CHECK_STR(out.fields.items[2].label, S("S (von Mises)"));
    CHECK_STR(out.fields.items[3].label, S("rho"));
    arena_free(a);
}

TEST(nothing_to_draw_and_no_step) {
    Arena *a = arena_new();
    Dataset d = data_new(a);
    ConvertRequest r = convert_request(S("x.vtu"));
    StreamRequest stream = {.array = S("U"), .max_steps = 100};
    SimResult out;
    Err err = {};
    CHECK(!simres_from_dataset(a, &d, &r, &out, &err));
    CHECK_STR(err.msg,
              S("nothing to draw: the mesh has no surface, no line cells, and no section or streamline was made"));
    data_array(a, &d.steps.items[0].point_data, "U", 3, nullptr, 0);
    r.streamlines = &stream;
    r.deform = S("U");
    CHECK(!simres_from_dataset(a, &d, &r, &out, &err));
    CHECK_INT(err.kind, SIMRES_REQUEST);
    d.steps.len = 0;
    CHECK(!simres_from_dataset(a, &d, &r, &out, &err));
    CHECK_INT(err.kind, SIMRES_INVALID);
    arena_free(a);
}

TEST(nan_and_infinite_coordinates) {
    Arena *a = arena_new();
    Dataset d = bar(a);
    d.points.items[0].v[0] = NAN;
    d.points.items[5].v[1] = INFINITY;
    ConvertRequest r = convert_request(S("bar.vtu"));
    StreamRequest stream = {.array = S("DISP"), .max_steps = 100};
    r.streamlines = &stream;
    list_push(a, &r.sections, (CutPlane){{{0.5, 0, 0}}, {{1, 0, 0}}});
    r.deform = S("DISP");
    SimResult out;
    Err err = {};
    CHECK(simres_from_dataset(a, &d, &r, &out, &err));
    arena_free(a);
}

TEST_MAIN
