#include "cad.h"

Shape part(void) {
    Shape result = block(V(0, 0, 0), V(80, 30, 3));
    for (int i = 0; i < 14; i++) result = join(result, block(V(1 + 5.5 * i, 0, 3), V(3 + 5.5 * i, 30, 9)));
    return result;
}
