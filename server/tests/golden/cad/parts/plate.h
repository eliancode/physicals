// The drilled plate with a counterbore and a peg. PLATE_HOLE_X and PLATE_SINK_Z are what the changed build moves.
#include "cad.h"

static inline Shape plate(double fourth_hole_x, double sink_z) {
    const V holes[] = {V(-20, -10), V(20, -10), V(-20, 10), V(fourth_hole_x, 10)};
    Shape result = box(60, 40, 6);
    Shape drill = centered(cylinder(1.7, 20));
    for (int i = 0; i < 4; i++) result = cut(result, move(drill, holes[i].x, holes[i].y, 0));
    result = cut(result, move(cylinder(4, 4), 0, 0, sink_z));
    return join(result, move(cylinder(3, 5), 0, 12, 6));
}
