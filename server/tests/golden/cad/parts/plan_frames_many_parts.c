#include "arm.h"

Shape part(void) {
    Shape post = arm_post();
    Shape arm = move(arm_bar(), 0, 0, 40);
    const Place places[] = {{.at = V(0, 0, 0)}, {.at = V(0, 0, 5)}};
    motion("Go");
    follows(parts(arm, post), places, 2);
    return group("COMPOUND", post, arm);
}
