#include "cad.h"

Shape part(void) { return cut(centered(box(20, 20, 20)), centered(box(16, 16, 16))); }
