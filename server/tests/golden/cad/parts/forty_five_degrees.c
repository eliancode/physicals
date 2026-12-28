#include "cad.h"

Shape part(void) {
    Shape result = extrude(stand_xz(polygon(V(0, 0), V(10, 0), V(20, 10), V(0, 10))), 5);
    Shape lower = extrude(stand_xz(polygon(V(0, 0), V(4, 0), V(9, 4), V(0, 4))), 5);
    return join(result, move(lower, -10, 0, 0));
}
