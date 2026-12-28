#include "cad.h"

Shape part(void) {
    Shape result = box(6, 130, 30);
    for (int i = 0; i < 10; i++) result = join(result, move(box(8, 4 + 0.3 * i, 3), 3 + 4, -58 + 13 * i, 8 + i));
    result = join(result, move(extrude(polygon(V(0, 0), V(-20, 0), V(0, 12)), 5), -3, 0, 30));
    result = cut(result, move(turn_y(centered(cylinder(4, 40)), 90), 0, 0, 20));
    return cut(result, move(turn_y(centered(cylinder(8, 40)), 90), 0, 30, 20));
}
