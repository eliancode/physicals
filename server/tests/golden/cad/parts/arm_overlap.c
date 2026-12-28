#include "cad.h"
#include "arm.h"

Shape part(void) { return group("COMPOUND", arm_post(), move(arm_bar(), 0, 0, 38)); }
