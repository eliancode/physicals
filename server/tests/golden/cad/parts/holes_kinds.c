#include "cad.h"

Shape part(void) {
    Shape result = box(80, 30, 12);
    result = cut(result, move(cylinder(2, 8), -30, 0, 4));
    result = cut(result, move(cylinder(2.5, 7), -20, 0, 0));
    result = cut(result, join(move(cylinder(1.7, 20), -8, 0, 0), move(cylinder(3.2, 4), -8, 0, 8)));
    result = cut(result, join(move(cylinder(1.7, 20), 5, 0, 0), move(cone(1.7, 4.7, 3), 5, 0, 9)));
    result = cut(result, move(cylinder(2, 6), 18, 0, 3));
    return cut(result, move(tube(5, 3, 4), 30, 0, 8));
}
