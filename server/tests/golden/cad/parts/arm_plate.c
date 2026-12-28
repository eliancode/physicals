#include "cad.h"
#include "arm.h"

Shape part(void) {
    Shape arm = arm_bar();
    return group("COMPOUND", arm_post(), move(arm, 0, 0, 40), move(arm, 0, 20, 0));
}
