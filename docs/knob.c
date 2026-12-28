// Example volume knob, in mm. Print face down, with the D socket opening up.
#include "cad.h"

constexpr double DIAMETER = 32;
constexpr double HEIGHT = 16;
constexpr double FLUTES = 36;
constexpr double SHAFT = 6;
constexpr double ACROSS_FLAT = 4.5; // flat to opposite edge of shaft
constexpr double DEPTH = 12;
constexpr double CLEARANCE = 0.1;   // per side; test the fit on your printer

Shape part(void) {
    Shape knob = cylinder(DIAMETER / 2, HEIGHT);
    knob = chamfer(knob, edges_round(edges(knob), DIAMETER / 2), 1);
    Shape grip = ring(move(cylinder(1, HEIGHT), DIAMETER / 2 + 0.2, 0, 0), FLUTES);

    // Clip the circular bore at the shaft's flat so the knob transmits rotation.
    double radius = SHAFT / 2 + CLEARANCE;
    double flat = ACROSS_FLAT - SHAFT / 2 + CLEARANCE;
    Shape socket = common(cylinder(radius, DEPTH), move(box(2 * radius, 2 * radius, DEPTH), 0, flat - radius, 0));
    Shape pointer = move(box(1.2, 8, 0.8), 0, 10, 0);

    return cut(knob, grip, pointer, move(socket, 0, 0, HEIGHT - DEPTH));
}
