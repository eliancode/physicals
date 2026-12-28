#include "cad.h"

Shape part(void) {
    Shape result = centered(box(80, 80, 2));
    Shape drill = centered(cylinder(1.5, 5));
    for (int i = 0; i < 8; i++)
        for (int j = 0; j < 8; j++) result = cut(result, move(drill, -35 + 10 * i, -35 + 10 * j, 0));
    return result;
}
