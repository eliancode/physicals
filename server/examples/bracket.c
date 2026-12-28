// L-bracket: a foot and an upright, 3 mm thick, with two mounting holes in the foot and a filleted inner corner.
//
// Coordinates: the outer corner sits at the origin, X along the foot, Y across the width, Z up the upright. All in mm.

#include "cad.h"

// The sizes, written so that they show on the person's design card.
constexpr double FOOT_LENGTH = 40;    // X
constexpr double WIDTH = 20;          // Y
constexpr double UPRIGHT_HEIGHT = 30; // Z
constexpr double THICKNESS = 3;
constexpr double HOLE_DIAMETER = 3.4;
constexpr double FILLET_RADIUS = 2;

static const double HOLE_X[] = {10, 35}; // hole centres along X, centred across Y

Shape part(void) {
    Shape foot = block(V(0, 0, 0), V(FOOT_LENGTH, WIDTH, THICKNESS));
    Shape upright = block(V(0, 0, 0), V(THICKNESS, WIDTH, UPRIGHT_HEIGHT));
    Shape bracket = join(foot, upright);

    // The inner corner is the edge that lies both in the upright's inner face and in the foot's top face.
    Edges corner = edges_on(edges(bracket), V(THICKNESS, 0, 0), X_AXIS);
    corner = edges_on(corner, V(0, 0, THICKNESS), Z_AXIS);
    bracket = fillet(bracket, corner, FILLET_RADIUS);

    // hole() cuts downwards from z = 0, so each one is moved up to the top of the foot.
    Shape screw = hole(HOLE_DIAMETER, THICKNESS);
    for (int i = 0; i < 2; i++) bracket = cut(bracket, move(screw, HOLE_X[i], WIDTH / 2, THICKNESS));
    return bracket;
}
