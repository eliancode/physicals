#include "cad.h"

Shape part(void) { return join(centered(box(5, 5, 5)), move(centered(box(5, 5, 5)), 10, 0, 0)); }
