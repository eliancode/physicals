#include "cad.h"

Shape part(void) {
    Shape result = cut(sphere(6), move(centered(box(20, 20, 16)), 0, 0, -10));
    result = join(result, move(turn_y(centered(box(8, 8, 8)), 30), 20, 0, 0));
    return join(result, move(torus(6, 2), 40, 0, 0));
}
