#include "cad.h"

Shape part(void) {
    Shape result = cut(centered(box(30, 20, 10)), move(centered(box(20, 12, 10)), 0, 0, 3));
    result = fillet(result, edges_along(edges(result), Z_AXIS), 2);
    return chamfer(result, edges_of(faces_facing(faces(result), V(0, 0, -1))), 0.8);
}
