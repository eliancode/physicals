#include "arm.h"

Shape part(void) {
    Shape post = arm_post();
    Shape arm = move(arm_bar(), 0, 0, 40);
    buy("arm", -1, nullptr);
    return group("COMPOUND", post, arm);
}
