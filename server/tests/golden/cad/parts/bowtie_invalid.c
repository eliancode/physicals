#include "cad.h"

Shape part(void) { return extrude(polygon(V(0, 0), V(10, 10), V(10, 0), V(0, 10)), 5); }
