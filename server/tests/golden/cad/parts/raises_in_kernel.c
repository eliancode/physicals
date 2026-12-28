#include "cad.h"

Shape part(void) {
    Shape cube = centered(box(5, 5, 5));
    return fillet(cube, edges(cube), 4);
}
