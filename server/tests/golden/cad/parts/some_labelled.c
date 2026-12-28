#include "cad.h"
#include "arm.h"

Shape part(void) { return group("COMPOUND", arm_post(), move(centered(box(5, 5, 5)), 20, 0, 0)); }
