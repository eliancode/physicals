#include "cad.h"

Shape part(void) {
    printf("hello from the agent script\n");
    return centered(box(10, 10, 10));
}
