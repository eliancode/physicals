#include "arm.h"

Shape part(void) {
    Shape post = arm_post();
    Shape arm = move(arm_bar(), 0, 0, 40);
    for (int i = 0; i < 9; i++) {
        motion("Go");
        slides(arm, V(1, 0, 0));
    }
    return group("COMPOUND", post, arm);
}
