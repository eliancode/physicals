#include "arm.h"

Shape part(void) {
    Shape post = arm_post();
    Shape arm = move(arm_bar(), 0, 0, 40);
    const Place places[] = {{.at = V(0, 0, 0)}};
    motion("Go");
    follows(arm, places, 1);
    return group("COMPOUND", post, arm);
}
