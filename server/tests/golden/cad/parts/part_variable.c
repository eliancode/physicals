#include "cad.h"

Shape part(void) {
    Shape other = centered(box(1, 1, 1));
    (void)other;
    return centered(box(3, 4, 5));
}
