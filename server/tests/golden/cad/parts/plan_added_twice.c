#include "arm.h"

Shape part(void) {
    Shape post = arm_post();
    Shape arm = move(arm_bar(), 0, 0, 40);
    step("a", every("arm"));
    step("b", every("arm"));
    return group("COMPOUND", post, arm);
}
