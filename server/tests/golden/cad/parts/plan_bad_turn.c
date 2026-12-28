#include "arm.h"

Shape part(void) {
    Shape post = arm_post();
    Shape arm = move(arm_bar(), 0, 0, 40);
    motion("Go");
    turns(arm, NAN, V(0, 0, 0), V(0, 0, 1));
    return group("COMPOUND", post, arm);
}
