#include "cad.h"

Shape part(void) {
    Shape body = label(block(V(-10, -10, -5), V(10, 10, 5)), "body", nullptr);
    Shape nut = label(block(V(-2, -2, -1), V(2, 2, 1)), "nut", nullptr);
    buy("nut", 0, nullptr);
    return group("COMPOUND", body, move(nut, 0, 0, 6));
}
