#include "cad.h"

Shape part(void) {
    Shape result = centered(box(160, 20, 4));
    for (int i = 0; i < 14; i++) result = cut(result, move(centered(cylinder(2, 9)), -70 + 10.5 * i, 0, 0));
    return result;
}
