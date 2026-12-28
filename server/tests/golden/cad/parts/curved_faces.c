#include "cad.h"

Shape part(void) {
    Shape result = move(torus(12, 3), 0, 0, 8);
    result = join(result, loft(circle(9), move(rect(10, 10), 0, 0, 8)));
    result = join(result, move(sphere(8), 30, 0, 8));
    return join(result, move(turn_y(centered(box(8, 8, 20)), 20), -30, 0, 0));
}
