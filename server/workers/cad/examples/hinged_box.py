"""A small box with a hinged lid: an assembly of four parts, how it opens and how to put it together. All in mm.

Each part is drawn the way it is printed (flat on z=0) and then placed. `result` is a Compound whose children have a
label; `moves`, `steps`, `buy` and `tools` use the same dimensions, so they follow when a dimension changes.
"""

from build123d import Axis, Box, Color, Compound, Cylinder, Plane, Polyline, Pos, Rot, extrude, fillet, make_face

LENGTH = 70.0  # X, outside
WIDTH = 50.0  # Y, outside
HEIGHT = 25.0  # of the box, without the lid
WALL = 2.4  # outer walls
LID = 3.0  # lid thickness
PIN = 3.0  # hinge pin diameter
PIN_FIT = 0.3  # clearance around the pin
KNUCKLE = 6.0  # hinge knuckle diameter; half of it is the lid's thickness
SIDE_GAP = 0.4  # between the knuckles
MAGNET_D = 6.0
MAGNET_H = 2.0

HINGE_Y = WIDTH / 2 + KNUCKLE / 2
THIRD = LENGTH / 3


def knuckle(x0, x1, z, foot):
    """A hinge knuckle along X, held by a web under the pin that meets the wall `foot` mm below it."""
    r, wall, length = KNUCKLE / 2, WIDTH / 2 - 0.5, x1 - x0
    low = min(foot, r) if foot <= r else r * 0.7071
    out = HINGE_Y if foot <= r else HINGE_Y + r * 0.7071
    side = Polyline((wall, z), (HINGE_Y, z), (out, z - low), (wall, z - foot), close=True)
    web = Pos(x0, 0, 0) * extrude(make_face(Plane.YZ * side), length, dir=(1, 0, 0))
    turned = Pos((x0 + x1) / 2, HINGE_Y, z) * Rot(0, 90, 0)
    return turned * Cylinder(r, length) + web - turned * Cylinder((PIN + PIN_FIT) / 2, length + 1)


# The box, open side up. The pin sits at the height of the box' rim.
shell = Pos(0, 0, HEIGHT / 2) * Box(LENGTH, WIDTH, HEIGHT)
shell = fillet(shell.edges().filter_by(Axis.Z), 3)
inside = Pos(0, 0, HEIGHT / 2 + WALL) * Box(LENGTH - 2 * WALL, WIDTH - 2 * WALL, HEIGHT)
corner = Pos(0, -WIDTH / 2 + WALL + 4, HEIGHT / 2) * Box(MAGNET_D + 4, 8.2, HEIGHT)
pocket = Pos(0, -WIDTH / 2 + WALL + 4, HEIGHT - MAGNET_H / 2) * Cylinder(MAGNET_D / 2 + 0.1, MAGNET_H)
room = Pos(0, HINGE_Y, HEIGHT) * Rot(0, 90, 0) * Cylinder(KNUCKLE / 2 + 0.4, THIRD)
base = shell - inside + corner - pocket - room
for x0, x1 in ((-LENGTH / 2 + 3, -THIRD / 2 - SIDE_GAP / 2), (THIRD / 2 + SIDE_GAP / 2, LENGTH / 2 - 3)):
    base += knuckle(x0, x1, HEIGHT, foot=8)  # 45 degrees or steeper, so it prints without supports
base.label, base.color = "box", Color("#5b8def")

# The lid, printed with its top on the bed. In that position the pin is at the height of the lid's inner face.
plate = Pos(0, 0, LID / 2) * Box(LENGTH, WIDTH, LID)
plate = fillet(plate.edges().filter_by(Axis.Z), 3)
lid_pocket = Pos(0, WIDTH / 2 - WALL - 4, LID - MAGNET_H / 2) * Cylinder(MAGNET_D / 2 + 0.1, MAGNET_H)
sides = [
    Pos(x, -HINGE_Y, LID) * Rot(0, 90, 0) * Cylinder(KNUCKLE / 2 + 0.4, THIRD)
    for x in (-THIRD - SIDE_GAP / 2, THIRD + SIDE_GAP / 2)
]
lid = plate - lid_pocket - sides[0] - sides[1]
lid += Rot(0, 0, 180) * knuckle(-THIRD / 2 + SIDE_GAP / 2, THIRD / 2 - SIDE_GAP / 2, LID, foot=LID)
lid.label, lid.color = "lid", Color("#f4b740")
closed_lid = Pos(0, 0, HEIGHT + LID) * Rot(180, 0, 0) * lid

pin = Cylinder(PIN / 2, LENGTH - 6)
pin.label = "hinge pin"
placed_pin = Pos(0, HINGE_Y, HEIGHT) * Rot(0, 90, 0) * pin
print_as = {"hinge pin": Rot(0, 90, 0)}  # lying down: layers along the pin, not across it

magnet = Cylinder(MAGNET_D / 2, MAGNET_H)
magnet.label, magnet.color = "6 x 2 mm magnet", Color("#b8bcc4")
box_magnet = Pos(0, -WIDTH / 2 + WALL + 4, HEIGHT - MAGNET_H / 2) * magnet
lid_magnet = Pos(0, -WIDTH / 2 + WALL + 4, HEIGHT + MAGNET_H / 2) * magnet

result = Compound(label="hinged box", children=[base, closed_lid, placed_pin, box_magnet, lid_magnet])

moves = [
    {
        "name": "Open the lid",
        "parts": [{"part": [closed_lid, lid_magnet], "turn": -110, "at": (0, HINGE_Y, HEIGHT), "axis": (1, 0, 0)}],
    }
]
steps = [
    {"add": base, "text": "Stand the box on the table."},
    {"add": box_magnet, "from": (0, 0, 30), "text": "Glue one magnet into the pocket in the box."},
    {"add": [closed_lid, lid_magnet], "from": (0, 0, 50),
     "text": "Glue the other magnet into the lid so that the two attract, then set the lid on the hinge."},
    {"add": placed_pin, "from": (LENGTH, 0, 0), "text": "Push the pin through the hinge from the side."},
]
buy = [{"name": "6 x 2 mm magnet"}, {"name": "Superglue", "note": "a drop per magnet"}]
