// A million tetrahedra through every part of the geometry. The times are printed; a release build gives real ones.
#include "_convert_data.c"
#include "test.h"

#if defined(__SANITIZE_ADDRESS__) || (defined(__has_feature) && __has_feature(address_sanitizer))
#define SIDE 16
#else
#define SIDE 56 // 6 * 56^3 = 1,053,696 tetrahedra
#endif

#define TIMED(label, ...)                                                                                              \
    do {                                                                                                               \
        int64_t from_ = mono_ms();                                                                                     \
        __VA_ARGS__;                                                                                                   \
        printf("  %-28s %5lld ms\n", label, (long long)(mono_ms() - from_));                                           \
    } while (0)

TEST(a_million_tetrahedra) {
    Arena *a = arena_new();
    const size_t n[3] = {SIDE, SIDE, SIDE};
    const double size[3] = {SIDE, SIDE, SIDE};
    Dataset d = data_box(a, n, size, true);
    printf("  %zu tetrahedra, %zu points\n", (size_t)d.cell_types.len, d.points.len);

    Surface surface;
    TIMED("outer surface", boundary_surface(a, &d, &surface));
    CHECK_INT(surface.triangles.len, 12 * SIDE * SIDE);
    U32Lists strips;
    TIMED("line strips", line_strips(a, &d, &strips));
    Section section;
    TIMED("plane section", plane_section(a, &d, (CutPlane){{{0, 0, SIDE / 2.0 + 0.3}}, {{0.1, 0.2, 1}}}, &section));
    CHECK(section.triangles.len > 0);

    double *cell_values = NEW_N(a, double, d.cell_types.len * 6);
    for (size_t i = 0; i < d.cell_types.len * 6; i++) cell_values[i] = (double)(i % 17);
    Array stress = {.name = S("S"), .components = 6, .values = {cell_values, d.cell_types.len * 6, 0}}, at_points;
    TIMED("cell to point", cell_to_point(a, &d, &stress, &at_points));
    F64List scalar;
    Err err = {};
    TIMED("von Mises", CHECK(array_scalar(a, &at_points, (Component){COMP_VON_MISES, 0}, &scalar, &err)));
    TIMED("max principal", CHECK(array_scalar(a, &at_points, (Component){COMP_MAX_PRINCIPAL, 0}, &scalar, &err)));

    P3List velocity = {};
    for (size_t i = 0; i < d.points.len; i++) list_push(a, &velocity, (P3){{1, 0.2, 0}});
    StreamOptions o = {.max_steps = 2000, .step_fraction = 0.3, .both_directions = true};
    seeds_on_line(a, (P3){{0.5, 0.5, 0.5}}, (P3){{0.5, SIDE - 0.5, SIDE - 0.5}}, 50, &o.seeds);
    StreamlineList lines;
    TIMED("50 streamlines", streamlines(a, &d, &velocity, &o, &lines));
    CHECK_INT(lines.len, 50);

    ArrayList *arrays = &d.steps.items[0].point_data;
    Array u = {.name = S("U"), .components = 3};
    for (size_t i = 0; i < d.points.len * 3; i++) list_push(a, &u.values, i % 3 ? 0.1 : 1.0);
    list_push(a, arrays, u);
    ConvertRequest r = convert_request(S("big.vtu"));
    StreamRequest stream = {.array = S("U"), .max_steps = 2000};
    r.streamlines = &stream;
    r.deform = S("U");
    list_push(a, &r.sections, (CutPlane){{{0, 0, SIDE / 2.0 + 0.3}}, {{0, 0, 1}}});
    SimResult out;
    bool ok;
    TIMED("whole conversion", ok = simres_from_dataset(a, &d, &r, &out, &err));
    CHECK(ok);
    arena_free(a);
}

TEST_MAIN
