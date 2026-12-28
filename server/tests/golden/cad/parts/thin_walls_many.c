#include "cad.h"

Shape part(void) {
    Shape result = centered(box(60, 20, 10));
    for (int i = 0; i < 6; i++)
        result = cut(result, move(centered(box(9.5 - 0.05 * i, 19.4, 10)), -25 + 10 * i, 0, 2));
    return result;
}
