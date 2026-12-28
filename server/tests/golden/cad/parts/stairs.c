#include "cad.h"

Shape part(void) {
    Shape result = block(V(0, 0, 0), V(4, 10, 2));
    for (int i = 1; i < 18; i++) result = join(result, block(V(4 * i, 0, 0), V(4 * i + 4, 10, 2 + i)));
    return result;
}
