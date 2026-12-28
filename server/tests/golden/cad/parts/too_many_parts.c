#include "cad.h"

#define TEN(x) \
    group("COMPOUND", move(cube, 2 * (x), 0, 0), move(cube, 2 * (x) + 2, 0, 0), move(cube, 2 * (x) + 4, 0, 0),         \
          move(cube, 2 * (x) + 6, 0, 0), move(cube, 2 * (x) + 8, 0, 0), move(cube, 2 * (x) + 10, 0, 0),                \
          move(cube, 2 * (x) + 12, 0, 0), move(cube, 2 * (x) + 14, 0, 0), move(cube, 2 * (x) + 16, 0, 0),              \
          move(cube, 2 * (x) + 18, 0, 0))

// group() takes its parts as arguments, so 301 of them go in as groups of ten.
Shape part(void) {
    Shape cube = label(block(V(-0.5, -0.5, -0.5), V(0.5, 0.5, 0.5)), "cube", nullptr);
    Shape all = cube;
    for (int i = 0; i < 30; i++) all = group("COMPOUND", all, TEN(1 + 10 * i));
    return all;
}
