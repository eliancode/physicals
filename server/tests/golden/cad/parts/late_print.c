#include "cad.h"
#include <stdlib.h>

static void late(void) { puts("late"); }

Shape part(void) {
    atexit(late); // the answer is written before this could run
    return centered(box(1, 1, 1));
}
