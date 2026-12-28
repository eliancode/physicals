#include "cad.h"

Shape part(void) {
    Shape result = centered(box(60, 40, 30));
    result = cut(result, move(turn_x(centered(cylinder(3, 60)), 90), -18, 0, 0));
    result = cut(result, move(turn_y(centered(cylinder(2, 80)), 90), 0, 8, 0));
    return cut(result, move(turn_y(centered(cylinder(2.5, 80)), 30), 10, -8, 5));
}
