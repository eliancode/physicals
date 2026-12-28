#include "plate.h"

Shape part(void) {
    Shape result = plate(20, 2);
    printf("width %.1f\n", bounds(result).size.x);
    check(false, "the slot must be 6.2 wide");
    return result;
}
