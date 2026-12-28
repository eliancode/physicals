#include "arm.h"

Shape part(void) {
    Shape post = arm_post();
    Shape arm = move(arm_bar(), 0, 0, 40);
    print_as("arm", V(0, 90, 0));
    return group("COMPOUND", post, arm);
}
