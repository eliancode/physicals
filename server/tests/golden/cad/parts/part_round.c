#include "cad.h"

Shape part(void) {
    Shape result = box(70, 30, 8);
    result = cut(result, move(extrude(slot(20, 6), 16), -18, 0, -4));
    Shape notched = cut(cylinder(5, 8), move(box(12, 6, 8), 0, 7, 0));
    result = cut(result, move(notched, 8, 0, 0));
    return cut(result, move(cylinder(6, 8), 35, 0, 0));
}
