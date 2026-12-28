#include "arm.h"

Shape part(void) {
    Shape post = arm_post();
    Shape placed = move(arm_bar(), 0, 0, 40);
    Shape wall = arm_wall();
    motion("Swing");
    turns(every("arm"), -90, V(0, 0, 0), V(0, 0, 1));
    return group("COMPOUND", post, placed, wall);
}
