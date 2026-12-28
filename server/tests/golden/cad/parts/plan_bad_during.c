#include "arm.h"

Shape part(void) {
    Shape post = arm_post();
    Shape arm = move(arm_bar(), 0, 0, 40);
    motion("Go");
    slides(arm, V(1, 0, 0));
    during(0.6, 0.2);
    return group("COMPOUND", post, arm);
}
