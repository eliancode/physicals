#include "cad.h"

Shape part(void) {
    for (int i = 0; i < 600; i++) printf("line %d \x1b[31mred\x1b[0m ü\n", i);
    fprintf(stderr, "to stderr\n");
    return centered(box(2, 2, 2));
}
