#include "cad.h"

Shape part(void) {
    Shape result = centered(box(280, 40, 3));
    for (int i = 0; i < 27; i++) result = cut(result, move(centered(cylinder(1 + 0.1 * i, 9)), -130 + 10 * i, 0, 0));
    return result;
}
