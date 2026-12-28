#include "cad.h"

Shape part(void) { return group("COMPOUND", centered(box(10, 10, 10))); }
