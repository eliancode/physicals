#include "cad.h"

Shape part(void) {
    Shape r[14];
    for (int i = 0; i < 14; i++) {
        Shape block_ = centered(box(10, 10, 5));
        r[i] = move(fillet(block_, edges_along(edges(block_), Z_AXIS), 0.5 + 0.25 * i), 14 * i, 0, 0);
    }
    return group("COMPOUND", r[0], r[1], r[2], r[3], r[4], r[5], r[6], r[7], r[8], r[9], r[10], r[11], r[12], r[13]);
}
