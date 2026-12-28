#include "cad.h"

Shape part(void) { return group("COMPOUND", centered(box(10, 10, 10)), move(centered(box(10, 10, 10)), 5, 0, 0)); }
