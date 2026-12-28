// A case around the phone, its pocket moved off centre by `x`.
#include "cad.h"

static inline Shape phone_case(double x) {
    return cut(box(50, 30, 12), move(box(40.6, 20.6, 20), x, 0, 2));
}
