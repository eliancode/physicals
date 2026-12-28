#include "cad.h"

Shape part(void) { return join(box(10, 10, 20), move(centered(box(12, 10, 2)), 10, 0, 15)); }
