#include "cad.h"

Shape part(void) {
    Shape result = block(V(0, 0, 0), V(80, 30, 4));
    for (int i = 0; i < 14; i++) result = cut(result, block(V(0.8 + 5.5 * i, -1, -1), V(3.2 + 5.5 * i, 31, 7)));
    return move(result, 0, 0, 3.2);
}
