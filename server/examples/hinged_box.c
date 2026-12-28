// A small box with a hinged lid: a design of several parts, how it opens and how to put it together. All in mm.
//
// Each part is drawn the way it is printed, labelled, and then placed. part() returns them as a group; motion(), step()
// and buy() use the same sizes, so they follow when a size changes.

#include "cad.h"

constexpr double LENGTH = 70;    // X, outside
constexpr double WIDTH = 50;     // Y, outside
constexpr double HEIGHT = 25;    // of the box, without the lid
constexpr double WALL = 2.4;     // outer walls
constexpr double LID = 3;        // lid thickness
constexpr double PIN = 3;        // hinge pin diameter
constexpr double PIN_FIT = 0.3;  // clearance around the pin
constexpr double KNUCKLE = 6;    // hinge knuckle diameter; half of it is the lid's thickness
constexpr double SIDE_GAP = 0.4; // between the knuckles
constexpr double MAGNET_D = 6;
constexpr double MAGNET_H = 2;

// Sizes that follow from the ones above. As #define they stay off the design card.
#define HINGE_Y (WIDTH / 2 + KNUCKLE / 2) // where the pin runs
#define THIRD (LENGTH / 3)                // of the hinge's length: box, lid, box
#define MAGNET_Y (-WIDTH / 2 + WALL + 4)  // where the magnets sit

// A hinge knuckle along X from x0 to x1, its pin at height z, held by a web under the pin that meets the wall `foot` mm
// below it. A web steeper than 45 degrees prints without supports.
static Shape knuckle(double x0, double x1, double z, double foot) {
    double r = KNUCKLE / 2, wall = WIDTH / 2 - 0.5, length = x1 - x0;
    bool short_web = foot <= r;
    double low = short_web ? foot : r * 0.7071;
    double out = short_web ? HINGE_Y : HINGE_Y + r * 0.7071;

    // The web's side view, drawn in the Y-Z plane and extruded along X.
    Shape side = stand_yz(polygon(V(wall, z), V(HINGE_Y, z), V(out, z - low), V(wall, z - foot)));
    Shape web = move(extrude(side, length), x0, 0, 0);

    // A cylinder stands upright; turned about Y it lies along X.
    Shape barrel = move(turn_y(centered(cylinder(r, length)), 90), (x0 + x1) / 2, HINGE_Y, z);
    Shape bore = move(turn_y(centered(cylinder((PIN + PIN_FIT) / 2, length + 1)), 90), (x0 + x1) / 2, HINGE_Y, z);
    return cut(join(barrel, web), bore);
}

// The box, open side up. The pin sits at the height of its rim.
static Shape box_part(void) {
    Shape shell = rounded_box(LENGTH, WIDTH, HEIGHT, 3);
    Shape inside = move(box(LENGTH - 2 * WALL, WIDTH - 2 * WALL, HEIGHT), 0, 0, WALL);
    Shape corner = move(box(MAGNET_D + 4, 8.2, HEIGHT), 0, MAGNET_Y, 0); // holds the magnet
    Shape pocket = move(cylinder(MAGNET_D / 2 + 0.1, MAGNET_H), 0, MAGNET_Y, HEIGHT - MAGNET_H);
    Shape room = move(turn_y(centered(cylinder(KNUCKLE / 2 + 0.4, THIRD)), 90), 0, HINGE_Y, HEIGHT); // for the lid's

    Shape result = cut(join(cut(shell, inside), corner), pocket, room);
    result = join(result, knuckle(-LENGTH / 2 + 3, -THIRD / 2 - SIDE_GAP / 2, HEIGHT, 8));
    return join(result, knuckle(THIRD / 2 + SIDE_GAP / 2, LENGTH / 2 - 3, HEIGHT, 8));
}

// The lid, printed with its top on the bed. In that position the pin is at the height of the lid's inner face.
static Shape lid_part(void) {
    Shape plate = rounded_box(LENGTH, WIDTH, LID, 3);
    Shape pocket = move(cylinder(MAGNET_D / 2 + 0.1, MAGNET_H), 0, -MAGNET_Y, LID - MAGNET_H);
    Shape room = turn_y(centered(cylinder(KNUCKLE / 2 + 0.4, THIRD)), 90); // for the box's knuckles
    Shape result = cut(plate, pocket, move(room, -THIRD - SIDE_GAP / 2, -HINGE_Y, LID),
                       move(room, THIRD + SIDE_GAP / 2, -HINGE_Y, LID));

    Shape own = knuckle(-THIRD / 2 + SIDE_GAP / 2, THIRD / 2 - SIDE_GAP / 2, LID, LID);
    return join(result, turn_z(own, 180));
}

Shape part(void) {
    Shape base = label(box_part(), "box", "#5b8def");

    Shape lid = label(lid_part(), "lid", "#f4b740");
    Shape closed_lid = move(turn_x(lid, 180), 0, 0, HEIGHT + LID);

    // A part's own file has it as it was made, without the turns and moves. So the pin is made standing, and print_as
    // lays it down: its layers then run along the pin, not across it.
    Shape pin = label(cylinder(PIN / 2, LENGTH - 6), "hinge pin", nullptr);
    Shape placed_pin = move(turn_y(pin, 90), -(LENGTH - 6) / 2, HINGE_Y, HEIGHT);
    print_as("hinge pin", 0, 90, 0);

    Shape magnet = label(cylinder(MAGNET_D / 2, MAGNET_H), "6 x 2 mm magnet", "#b8bcc4");
    Shape box_magnet = move(magnet, 0, MAGNET_Y, HEIGHT - MAGNET_H);
    Shape lid_magnet = move(magnet, 0, MAGNET_Y, HEIGHT);

    motion("Open the lid");
    turns(parts(closed_lid, lid_magnet), -110, V(0, HINGE_Y, HEIGHT), X_AXIS);

    step("Stand the box on the table.", base);
    step_from("Glue one magnet into the pocket in the box.", box_magnet, V(0, 0, 30));
    step_from("Glue the other magnet into the lid so that the two attract, then set the lid on the hinge.",
              parts(closed_lid, lid_magnet), V(0, 0, 50));
    step_from("Push the pin through the hinge from the side.", placed_pin, V(LENGTH, 0, 0));
    buy("6 x 2 mm magnet", 0, nullptr); // 0: one for every part with that label
    buy("Superglue", 0, "a drop per magnet");

    return group("hinged box", base, closed_lid, placed_pin, box_magnet, lid_magnet);
}
