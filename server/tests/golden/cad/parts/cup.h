// A cup, with its hollow moved off centre by `x`.
#include "cad.h"

static inline Shape cup(double x) {
    return cut(centered(box(30, 30, 20)), move(centered(box(26, 26, 20)), x, 0, 2));
}
