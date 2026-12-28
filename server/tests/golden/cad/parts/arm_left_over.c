#include "cad.h"
#include "arm.h"

Shape part(void) {
    Shape post = arm_post();
    Shape placed = move(arm_bar(), 0, 0, 40);
    Shape rod = move(label(middled(1, 40), "rod", nullptr), 0, 0, 60);
    step("Stand it up.", post);
    return group("COMPOUND", post, placed, rod);
}
