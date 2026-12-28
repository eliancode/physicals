#include "arm.h"

Shape part(void) {
    Shape post = arm_post();
    Shape arm = move(arm_bar(), 0, 0, 40);
    motion("Go");
    turns(arm, 9, V(0, 0, 0), V(0, 0, 0));
    return group("COMPOUND", post, arm);
}
