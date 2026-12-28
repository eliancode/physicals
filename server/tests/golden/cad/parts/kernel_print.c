#include "cad.h"

Shape part(void) {
    puts("kernel says hello");
    return centered(box(10, 10, 10));
}
