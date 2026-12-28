#include "cad.h"

static void radius(int x) { check(false, "bad radius %d", x); }

Shape part(void) {
    radius(3);
    return box(1, 1, 1);
}
