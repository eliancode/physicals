#include "cad.h"

Shape part(void) {
    Shape result = centered(box(60, 40, 30));
    result = cut(result, move(turn_y(centered(cylinder(3, 24)), 35), -15, 0, 15));
    result = cut(result, move(turn_y(centered(cylinder(2.5, 20)), 35), 12, 0, -15));
    Shape stepped = join(centered(cylinder(2, 30)), move(centered(cylinder(4, 6)), 0, 0, 12));
    return cut(result, move(turn_x(stepped, 30), 8, 12, 9));
}
