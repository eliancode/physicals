#include "cad.h"

Shape part(void) { return cut(centered(box(5, 5, 5)), centered(box(10, 10, 10))); }
