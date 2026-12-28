#include "cad.h"

Shape part(void) { return group("COMPOUND", centered(box(5, 5, 5)), move(centered(box(5, 5, 5)), 20, 0, 0)); }
