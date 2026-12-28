#include "arm.h"

Shape part(void) {
    Shape post = arm_post();
    Shape arm = move(arm_bar(), 0, 0, 40);
    Shape drawn = arm_bar();
    step("Put it on", drawn);
    return group("COMPOUND", post, arm);
}
