#include "cad.h"

Shape part(void) {
    Shape slab = label(block(V(-75, -75, -1.5), V(75, 75, 1.5)), "slab", nullptr);
    return group("COMPOUND", slab, move(slab, 0, 0, 10), move(slab, 0, 0, 20));
}
