#include "cad.h"

Shape part(void) {
    Shape sheet = label(block(V(-10, -10, -0.15), V(10, 10, 0.15)), "sheet", nullptr);
    Shape pair = join(block(V(-2.5, -2.5, -2.5), V(2.5, 2.5, 2.5)), block(V(7.5, -2.5, -2.5), V(12.5, 2.5, 2.5)));
    return group("COMPOUND", move(sheet, 0, 0, 20), label(pair, "pair", nullptr));
}
