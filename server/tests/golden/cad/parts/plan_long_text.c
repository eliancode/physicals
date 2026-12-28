#include "arm.h"

Shape part(void) {
    Shape post = arm_post();
    Shape arm = move(arm_bar(), 0, 0, 40);
    char text[162] = {};
    for (int i = 0; i < 161; i++) text[i] = 0x78;
    step(text, every("arm"));
    return group("COMPOUND", post, arm);
}
