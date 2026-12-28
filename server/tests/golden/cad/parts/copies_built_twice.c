#include "cad.h"
#include "arm.h"

static Shape peg(void) { return label(middled(2, 10), "peg", nullptr); }

Shape part(void) { return group("COMPOUND", peg(), move(peg(), 10, 0, 0), move(peg(), 20, 0, 0)); }
