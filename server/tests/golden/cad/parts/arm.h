// The post and the arm the assembly cases are made of. They are drawn where the recording's parts have them in their
// own coordinates. The group they go into has no name of its own there, which a STEP file calls "COMPOUND".
#include "cad.h"

static inline Shape arm_post(void) { return label(box(10, 10, 40), "post", nullptr); }
static inline Shape arm_bar(void) { return label(block(V(0, -3, 0), V(30, 3, 6)), "arm", nullptr); }
static inline Shape arm_wall(void) { return move(label(block(V(-20, -2, -30), V(20, 2, 30)), "wall", nullptr), 0, 25, 20); }

// A cylinder whose own coordinates have its middle at the origin: move() and centered() only place a shape, and a
// part's own file leaves the places out.
// Drawn from the top downwards, which lists its faces in the order build123d's cylinder has them.
static inline Shape middled(double r, double h) { return extrude(move(circle(r), 0, 0, h / 2), -h); }
