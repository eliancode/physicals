#include "cad.h"

Shape part(void) {
    Shape result = box(60, 30, 3);
    result = join(result, move(cylinder(5, 8), -20, 0, 3));
    result = join(result, move(cylinder(3, 4), -20, 0, 11));
    result = join(result, move(cone(8, 4, 10), 0, 0, 3));
    result = join(result, move(cylinder(6, 10), 20, 0, 3));
    return join(result, move(sphere(4), 20, 0, 13));
}
