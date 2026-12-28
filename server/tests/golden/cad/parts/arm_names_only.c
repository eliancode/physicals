#include "cad.h"
#include "arm.h"

Shape part(void) {
    // The names of the plan functions are free for variables.
    int steps = 12;
    int moves[] = {1, 2};
    const char *buy = "screws";
    (void)steps, (void)moves, (void)buy;
    return group("COMPOUND", arm_post(), move(arm_bar(), 0, 0, 40));
}
