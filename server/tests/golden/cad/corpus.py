"""The corpus: every case's source and the worker runs made on it. Used only by record.py.

compare.py does not import this: it reads cases/<name>/case.json, which record.py writes from here.
"""

from pathlib import Path

REPO = Path(__file__).resolve().parents[4]
EXAMPLES = REPO / "server/workers/cad/examples"
H = "from build123d import *\n"
CASES = {}

ALL_VIEWS = ['["front","back","left","right"]', '["top","bottom","iso","iso_back"]', '["iso_below"]']
MIN = "align=(Align.CENTER, Align.CENTER, Align.MIN)"


def case(name, source=None, *, raw=False, **options):
    """A case. `source` gets `from build123d import *` in front unless `raw`.

    views: the --views of the build run. design: pass --design. inspect: run `inspect` on the built STEP (True, or a
    list of extra argument lists, one run each). look: a list of extra argument lists for `look` runs. before: sources
    built first into the same folder. before_args: extra arguments. files: files to create first, path -> text.
    modules: more source files beside the part. args: extra build arguments. file: name of the source file.
    """
    if source is not None:
        options["source"] = source if raw else H + source
    assert name not in CASES, name
    CASES[name] = options


def look(views, *extra):
    return ["--views", views, *extra]


def zoom(x, y, z, size):
    return ["--zoom", f'{{"at": [{x}, {y}, {z}], "size": {size}}}']


def step_of(other):
    return f"{{CORPUS}}/{other}/model/part.step"


# ---- the examples and the sources of test_cad_build.py ---------------------------------------------------------------

case("example_bracket", (EXAMPLES / "bracket.py").read_text(), raw=True, views='["iso"]', design=True, inspect=True,
     look=[look(v) for v in ALL_VIEWS] + [look('["x=10","y=10","z=1.5"]'), look('["x=999","y=-999","z=999"]'),
                                          look('["x=10"]', *zoom(10, 10, 1.5, 8))])
case("example_hinged_box", (EXAMPLES / "hinged_box.py").read_text(), raw=True, views='["iso","x=0"]', design=True,
     inspect=True, look=[look('["front","top","right","iso_back"]')])
case("chatty", "print('hello from the agent script')\nfrom build123d import Box\nresult = Box(10, 10, 10)\n", raw=True)
case("kernel_print", "import ctypes\nctypes.CDLL(None).puts(b'kernel says hello')\nresult = Box(10, 10, 10)\n")
case("late_print", "import atexit, ctypes\natexit.register(ctypes.CDLL(None).puts, b'late')\n"
     "from build123d import Box\nresult = Box(1, 1, 1)\n", raw=True)
case("print_a_lot", "import sys\nfor i in range(600):\n    print(f'line {i} \\x1b[31mred\\x1b[0m ü')\n"
     "print('to stderr', file=sys.stderr)\nresult = Box(2, 2, 2)\n")
case("syntax_error", "from build123d import Box\nresult = Box(10, 10\n", raw=True)
case("no_result", "from build123d import Box, Cylinder\na = Box(10, 10, 10)\nb = Cylinder(2, 5)\n", raw=True)
case("nothing_defined", "x = 1\n")
case("single_shape", "from build123d import Box\nmy_box = Box(5, 6, 7)\nsame_box = my_box\n_hidden = Box(1, 1, 1)\n",
     raw=True, args=["--name", "single_box"])
case("part_variable", "other = Box(1, 1, 1)\npart = Box(3, 4, 5)\n")
case("build_part_result", "with BuildPart() as result:\n    Box(8, 9, 10)\n")
case("result_not_a_shape", "result = 42\n")
case("empty_result", "result = Box(5, 5, 5) - Box(10, 10, 10)\n")
case("face_only_result", "result = Compound(children=[Rectangle(5, 5)])\n")
case("big", "from build123d import Box\nresult = Box(300, 10, 10)\n", raw=True, views='["top"]')
case("too_thin", "result = Box(20, 10, 0.2)\n", views='["iso"]', inspect=True)
case("missing_source", None, args=[], file="nope.py")
case("not_a_py_file", "result = Box(1, 1, 1)\n", file="part.txt")
case("bad_name", "result = Box(1, 1, 1)\n", args=["--name", "../x"])
case("bad_views", "result = Box(1, 1, 1)\n", args=["--views", '["sideways"]'])
case("bad_timeout", "result = Box(1, 1, 1)\n", args=["--timeout-s", "0"])
case("bad_usage", "result = Box(1, 1, 1)\n", args=["--nope"])
case("timeout", "import time\ntime.sleep(30)\nfrom build123d import Box\nresult = Box(1, 1, 1)\n", raw=True,
     args=["--timeout-s", "1"])
case("sys_exit", "print('leaving')\nimport sys\nsys.exit(3)\n")
case("raises", "def check(x):\n    raise ValueError(f'bad radius {x}')\n\ncheck(3)\n")
case("raises_in_kernel", "result = fillet(Box(5, 5, 5).edges(), 4)\n")
case("sibling_module", "from sizes import SIDE\nresult = Box(SIDE, SIDE, SIDE)\n",
     modules={"sizes.py": "SIDE = 7\n"})

PLATE = """
HOLES = [(-20, -10), (20, -10), (-20, 10), (20, 10)]
result = Box(60, 40, 6, align=(Align.CENTER, Align.CENTER, Align.MIN))
for x, y in HOLES:
    result -= Pos(x, y, 0) * Cylinder(1.7, 20)
result -= Pos(0, 0, 2) * Cylinder(4, 4, align=(Align.CENTER, Align.CENTER, Align.MIN))
result += Pos(0, 12, 6) * Cylinder(3, 5, align=(Align.CENTER, Align.CENTER, Align.MIN))
"""
MOVED = PLATE.replace("(20, 10)]", "(21, 10)]").replace("Pos(0, 0, 2)", "Pos(0, 0, 5.8)")
case("plate", PLATE, views='["iso","top"]', design=True, inspect=True,
     look=[look('["x=0","y=0","z=4","iso"]'), look('["z=1"]', *zoom(20, 10, 1, 10))])
case("plate_same_again", PLATE, before=[H + PLATE])
case("plate_changed", MOVED, before=[H + PLATE], inspect=[["--compare-to", step_of("plate")]])
case("plate_fails_after_good",
     PLATE + "print('width', result.bounding_box().size.X)\nassert False, 'the slot must be 6.2 wide'\n",
     before=[H + PLATE])
case("plate_unreadable_before", "result = Box(5, 5, 5)\n", files={"out/part.step": "not a step file\n"})

CUP = "result = Box(30, 30, 20) - Pos({x}, 0, 2) * Box(26, 26, 20)\n"
case("cup", CUP.format(x=0), inspect=True)
case("cup_thin_wall", CUP.format(x=1.6), views='["top"]', inspect=True)
case("thin_walls_many", "result = Box(60, 20, 10)\nfor i in range(6):\n"
     "    result -= Pos(-25 + 10 * i, 0, 2) * Box(9.5 - 0.05 * i, 19.4, 10)\n", inspect=True)

PHONE = "result = Pos(0, 0, 2) * Box(40, 20, 8, align=(Align.CENTER, Align.CENTER, Align.MIN))\n"
CASE_SRC = """
result = Box(50, 30, 12, align=(Align.CENTER, Align.CENTER, Align.MIN))
result -= Pos({x}, 0, 2) * Box(40.6, 20.6, 20, align=(Align.CENTER, Align.CENTER, Align.MIN))
"""
case("phone", PHONE)
case("phone_case", CASE_SRC.format(x=0), inspect=[["--against", step_of("phone")]],
     look=[look('["iso","y=0"]', "--with", step_of("phone"))])
case("phone_case_shifted", CASE_SRC.format(x=0.5),
     inspect=[["--against", step_of("phone"), "--against", step_of("example_bracket")]],
     look=[look('["z=5"]', "--with", step_of("phone"), "--with", step_of("example_bracket"))])
case("far_apart", "result = Pos(0, 0, 40) * Box(5, 5, 5)\n", inspect=[["--against", step_of("phone")]])

POST = "result = Box(10, 10, 20, align=(Align.CENTER, Align.CENTER, Align.MIN))\n"
case("post", POST)
case("ledge", POST + "result += Pos(10, 0, 15) * Box(12, 10, 2)\n", inspect=[["--compare-to", step_of("post")]],
     compare=[["post", "ledge"], ["ledge", "post"], ["ledge", "ledge"]])

case("hollow", "result = Box(20, 20, 20) - Box(16, 16, 16)\n", views='["iso"]', inspect=True,
     look=[look('["x=0"]'), look('["x=-9"]'), look('["front","x=0","iso_below"]'),
           look('["x=0"]', *zoom(0, 9, 0, 1.5))])
case("small_box", "result = Box(5, 5, 5)\n",
     look=[look('["sideways"]'), look('["w=3"]'), look("[]"), look('["iso","iso","iso","iso","iso"]'),
           look("notjson")],
     inspect=[[], ["--against", "{WORK}/out/part.stl"], ["--compare-to", "{WORK}/missing.step"]])

ARM = """
post = Box(10, 10, 40, align=(Align.CENTER, Align.CENTER, Align.MIN))
post.label = "post"
arm = Box(30, 6, 6, align=(Align.MIN, Align.CENTER, Align.MIN))
arm.label = "arm"
placed = Pos(0, 0, 40) * arm
"""
TWO = "result = Compound(children=[post, placed])"
WALL = 'wall = Pos(0, 25, 20) * Box(40, 4, 60)\nwall.label = "wall"\n'
SWING = ('moves = [{"name": "Swing", "parts": [{"part": "arm", "turn": 90, "at": (0, 0, 0), "axis": (0, 0, 1)}]}]\n')
THREE = "result = Compound(children=[post, placed, wall])"
case("arm_clash", ARM + WALL + SWING + THREE, design=True, views='["iso"]')
case("arm_no_clash", ARM + WALL + SWING.replace("90", "-90") + THREE)
case("arm_overlap", ARM + "result = Compound(children=[post, Pos(0, 0, 38) * arm])")
case("arm_names_only", "steps = 12\nmoves = [1, 2]\nbuy = 'screws'\n" + ARM + TWO)
RODS = 'rod = Pos(0, 0, 60) * Cylinder(1, 40)\nrod.label = "rod"\nsteps = [{"add": post, "text": "Stand it up."}]\n'
case("arm_left_over", ARM + RODS + "result = Compound(children=[post, placed, rod])",
     files={"out/parts/old.stl": ""})
case("arm_plate", ARM + "result = Compound(children=[post, placed, Pos(0, 20, 0) * arm])", design=True)
case("arm_then_single", ARM + "result = post",
     before=[H + ARM + "result = Compound(children=[post, placed, Pos(0, 20, 0) * arm])"])
case("unlabelled_bodies", "result = Compound(children=[Box(5, 5, 5), Pos(20, 0, 0) * Box(5, 5, 5)])", inspect=True,
     design=True)
case("some_labelled", ARM + "result = Compound(children=[post, Pos(20, 0, 0) * Box(5, 5, 5)])")
case("touching_solids", "result = Box(5, 5, 5) + Pos(10, 0, 0) * Box(5, 5, 5)\n")

PLANS = {
    "unknown_label": 'moves = [{"name": "Go", "parts": [{"part": "leg", "slide": (1, 0, 0)}]}]',
    "no_turn": 'moves = [{"name": "Go", "parts": [{"part": "arm"}]}]',
    "no_axis": 'moves = [{"name": "Go", "parts": [{"part": "arm", "turn": 9, "at": (0, 0, 0)}]}]',
    "unknown_key": 'moves = [{"name": "Go", "parts": [{"part": "arm", "slid": (1, 0, 0)}]}]',
    "not_a_child": 'steps = [{"add": arm, "text": "Put it on"}]',
    "added_twice": 'steps = [{"add": "arm", "text": "a"}, {"add": "arm", "text": "b"}]',
    "long_text": 'steps = [{"add": "arm", "text": "' + "x" * 161 + '"}]',
    "buy_count": 'buy = [{"name": "arm", "count": 0}]',
    "print_as_label": 'print_as = {"leg": Rot(0, 90, 0)}',
    "print_as_type": 'print_as = {"arm": (0, 90, 0)}',
    "two_labels": 'post.label = "arm"',
    "long_label": 'post.label = "p" * 41',
    "file_name_clash": 'post.label = "Arm!"',
    "empty_file_name": 'post.label = "+++"',
    "entry_not_dict": 'moves = [{"name": "Go", "parts": [{"part": "arm", "slide": (1, 0, 0)}]}, 3]',
    "too_many_moves": 'moves = [{"name": "Go", "parts": [{"part": "arm", "slide": (1, 0, 0)}]}] * 9',
    "no_name": 'moves = [{"parts": [{"part": "arm", "slide": (1, 0, 0)}]}]',
    "parts_not_list": 'moves = [{"name": "Go", "parts": "arm"}]',
    "no_part": 'moves = [{"name": "Go", "parts": [{"slide": (1, 0, 0)}]}]',
    "bad_during": 'moves = [{"name": "Go", "parts": [{"part": "arm", "slide": (1, 0, 0), "during": (0.6, 0.2)}]}]',
    "zero_axis": 'moves = [{"name": "Go", "parts": [{"part": "arm", "turn": 9, "at": (0, 0, 0), "axis": (0, 0, 0)}]}]',
    "bad_turn": 'moves = [{"name": "Go", "parts": [{"part": "arm", "turn": "far", "at": (0,0,0), "axis": (0,0,1)}]}]',
    "bad_slide": 'moves = [{"name": "Go", "parts": [{"part": "arm", "slide": (1, 0)}]}]',
    "frames_and_turn": 'moves = [{"name": "Go", "parts": [{"part": "arm", "turn": 1, "frames": []}]}]',
    "frames_many_parts": 'moves = [{"name": "Go", "parts": [{"part": ["arm", "post"], "frames": []}]}]',
    "frames_one": 'moves = [{"name": "Go", "parts": [{"part": "arm", "frames": [Pos(0, 0, 0)]}]}]',
    "frames_type": 'moves = [{"name": "Go", "parts": [{"part": "arm", "frames": [1, 2]}]}]',
}
for key, plan in PLANS.items():
    case(f"plan_{key}", ARM + plan + "\n" + TWO)

case("assembly_full", ARM + '''
screw = Cylinder(1.5, 8)
screw.label, screw.color = "M3 x 8 screw", Color("#b8bcc4")
post.color = Color(0.2, 0.4, 1.0)
lower = Compound(label="screws", children=[Pos(3, 3, 44) * screw, Pos(3, -3, 44) * screw])
upper = Pos(0, 0, 40) * Compound(label="top", children=[arm, Pos(0, 0, 10) * lower])
result = Compound(label="thing", children=[post, upper])
moves = [
    {"name": "  Lift   and  turn ", "parts": [
        {"part": upper, "slide": (0, 0, 20), "during": (0, 0.5)},
        {"part": arm if False else "arm", "turn": 45, "at": (0, 0, 40), "axis": (0, 0, 2), "during": (0.5, 1)},
        {"part": "M3 x 8 screw", "turn": 180, "at": (0, 0, 0), "axis": (0, 0, 1), "slide": (0, 0, 5)},
    ]},
    {"name": "Frames", "parts": [{"part": "post", "frames": [Pos(0, 0, 0), Pos(0, 0, -5) * Rot(0, 0, 45),
                                                            Rot(0, 0, 200)]}]},
]
steps = [{"text": "Get ready."}, {"add": ["post"], "text": "Stand it."},
         {"add": upper, "from": (0, 0, 30), "text": "Put the top on."}]
buy = ["M3 x 8 screw", {"name": "Glue", "count": 2, "note": "a   drop"}]
tools = ["2 mm hex key", "knife"]
print_as = {"arm": Rot(90, 0, 0)}
''', design=True, views='["iso","front"]', inspect=True, look=[look('["iso","y=0"]')])
case("copies_built_twice", """
def peg():
    p = Cylinder(2, 10)
    p.label = "peg"
    return p
result = Compound(children=[Pos(x, 0, 0) * peg() for x in (0, 10, 20)])
""", design=True)
case("plate_too_full", """
slab = Box(150, 150, 3)
slab.label = "slab"
result = Compound(children=[Pos(0, 0, 10 * i) * slab for i in range(3)])
""")
case("one_printed_piece", """
body = Box(20, 20, 10)
body.label = "body"
nut = Box(4, 4, 2)
nut.label = "nut"
buy = ["nut"]
result = Compound(children=[body, Pos(0, 0, 6) * nut])
""")
case("too_many_parts", """
cube = Box(1, 1, 1)
cube.label = "cube"
result = Compound(children=[Pos(2 * i, 0, 0) * cube for i in range(301)])
""")
case("part_is_hollow_and_two", """
a = Box(20, 20, 0.3)
a.label = "sheet"
b = Box(5, 5, 5) + Pos(10, 0, 0) * Box(5, 5, 5)
b.label = "pair"
result = Compound(children=[Pos(0, 0, 20) * a, b])
""")

# ---- features ---------------------------------------------------------------------------------------------------------

case("holes_kinds", f"""
result = Box(80, 30, 12, {MIN})
result -= Pos(-30, 0, 4) * Cylinder(2, 8, {MIN})
result -= Pos(-20, 0, 0) * Cylinder(2.5, 7, {MIN})
result -= Pos(-8, 0, 0) * Cylinder(1.7, 20, {MIN}) + Pos(-8, 0, 8) * Cylinder(3.2, 4, {MIN})
result -= Pos(5, 0, 0) * Cylinder(1.7, 20, {MIN}) + Pos(5, 0, 9) * Cone(1.7, 4.7, 3, {MIN})
result -= Pos(18, 0, 3) * Cylinder(2, 6, {MIN})
result -= Pos(30, 0, 8) * (Cylinder(5, 4, {MIN}) - Cylinder(3, 4, {MIN}))
""", views='["top","y=0"]', inspect=True, design=True)
case("holes_axes", """
result = Box(60, 40, 30)
result -= Pos(-18, 0, 0) * Rot(90, 0, 0) * Cylinder(3, 60)
result -= Pos(0, 8, 0) * Rot(0, 90, 0) * Cylinder(2, 80)
result -= Pos(10, -8, 5) * Rot(0, 30, 0) * Cylinder(2.5, 80)
""", views='["front","right","iso"]', inspect=True)
case("part_round", f"""
result = Box(70, 30, 8, {MIN})
result -= extrude(SlotOverall(20, 6), 8, both=True).moved(Location((-18, 0, 4)))
result -= Pos(8, 0, 0) * (Cylinder(5, 8, {MIN}) - Pos(0, 7, 0) * Box(12, 6, 8, {MIN}))
result -= Pos(35, 0, 0) * Cylinder(6, 8, {MIN})
""", views='["top"]', inspect=True)
case("cylinders_cones", f"""
result = Box(60, 30, 3, {MIN})
result += Pos(-20, 0, 3) * Cylinder(5, 8, {MIN})
result += Pos(-20, 0, 11) * Cylinder(3, 4, {MIN})
result += Pos(0, 0, 3) * Cone(8, 4, 10, {MIN})
result += Pos(20, 0, 3) * Cylinder(6, 10, {MIN})
result += Pos(20, 0, 3) * Sphere(4).moved(Location((0, 0, 10)))
""", views='["iso","front"]', inspect=True, design=True)
case("fillets_chamfers", """
result = Box(30, 20, 10)
result -= Pos(0, 0, 3) * Box(20, 12, 10)
result = fillet(result.edges().filter_by(Axis.Z), 2)
result = chamfer(result.faces().sort_by(Axis.Z)[0].edges(), 0.8)
""", views='["iso","iso_below"]', inspect=True)
case("curved_faces", """
result = Pos(0, 0, 8) * Torus(12, 3)
result += loft([Plane.XY * Circle(9), Plane.XY.offset(8) * Rectangle(10, 10)])
result += Pos(30, 0, 8) * Sphere(8)
result += Pos(-30, 0, 0) * Rot(0, 20, 0) * Box(8, 8, 20)
""", views='["iso","top"]', inspect=[[], ["--against", step_of("phone")]])
case("many_same_holes", """
result = Box(80, 80, 2)
for i in range(8):
    for j in range(8):
        result -= Pos(-35 + 10 * i, -35 + 10 * j, 0) * Cylinder(1.5, 5)
""", views='["top"]', inspect=True)
case("many_kinds_of_holes", """
result = Box(280, 40, 3)
for i in range(27):
    result -= Pos(-130 + 10 * i, 0, 0) * Cylinder(1 + 0.1 * i, 9)
""", inspect=True)
case("many_corner_radii", """
result = [Pos(14 * i, 0, 0) * fillet(Box(10, 10, 5).edges().filter_by(Axis.Z), 0.5 + 0.25 * i) for i in range(14)]
result = Compound(children=result)
""", inspect=True)
case("stairs", "result = Box(4, 10, 2, align=Align.MIN)\nfor i in range(1, 18):\n"
     "    result += Pos(4 * i, 0, 0) * Box(4, 10, 2 + i, align=Align.MIN)\n", inspect=True, views='["front"]')
case("overhangs", f"""
result = Box(6, 130, 30, {MIN})
for i in range(10):
    result += Pos(3 + 4, -58 + 13 * i, 8 + i) * Box(8, 4 + 0.3 * i, 3, {MIN})
result += Pos(-3, 0, 30) * Rot(0, 0, 0) * extrude(make_face(Polyline((0, 0), (-20, 0), (0, 12), close=True)
                                                        .moved(Location((0, 0, 0)))), 5)
result -= Pos(0, 0, 20) * Rot(0, 90, 0) * Cylinder(4, 40)
result -= Pos(0, 30, 20) * Rot(0, 90, 0) * Cylinder(8, 40)
""", views='["front","iso_below"]', inspect=True)
case("forty_five_degrees", "result = extrude(make_face(Plane.XZ * Polyline((0, 0), (10, 0), (20, 10), (0, 10), "
     "close=True)), 5)\nresult += Pos(-10, 0, 0) * extrude(make_face(Plane.XZ * Polyline((0, 0), (4, 0), (9, 4), "
     "(0, 4), close=True)), 5)\n", inspect=True)
case("comb_fit", """
result = Box(80, 30, 3, align=Align.MIN)
for i in range(14):
    result += Pos(1 + 5.5 * i, 0, 3) * Box(2, 30, 6, align=Align.MIN)
""", inspect=[["--against", step_of("comb_other")]])
case("comb_other", """
result = Box(80, 30, 4, align=Align.MIN)
for i in range(14):
    result -= Pos(0.8 + 5.5 * i, -1, -1) * Box(2.4, 32, 8, align=Align.MIN)
result = Pos(0, 0, 3.2) * result
""")
case("interpenetrating", "result = Box(20, 20, 20)\n",
     inspect=[["--against", step_of("hollow")], ["--against", step_of("plate")]])

case("angled_blind", """
result = Box(60, 40, 30)
tilt = Rot(0, 35, 0)
result -= Pos(-15, 0, 15) * tilt * Cylinder(3, 24)
result -= Pos(12, 0, -15) * tilt * Cylinder(2.5, 20)
step = Cylinder(2, 30) + Pos(0, 0, 12) * Cylinder(4, 6)
result -= Pos(8, 12, 9) * Rot(30, 0, 0) * step
""", views='["iso","x=-15"]', inspect=True)
case("odd_faces", """
result = Pos(0, 0, 0) * Sphere(6) - Pos(0, 0, -10) * Box(20, 20, 16)
result += Pos(20, 0, 0) * Rot(0, 30, 0) * Box(8, 8, 8)
result += Pos(40, 0, 0) * Torus(6, 2)
""")
case("odd_faces_fit", "result = Pos(20, 0, -7) * Box(60, 20, 4)\n", inspect=[["--against", step_of("odd_faces")]])
ROW = "result = Box(160, 20, 4)\nfor i in range(14):\n    result -= Pos(-70 + 10.5 * i, 0, 0) * Cylinder(2, 9)\n"
case("row_drilled", ROW)
case("row_plain", "result = Box(160, 20, 4)\n", compare=[["row_drilled", "row_plain"], ["row_plain", "row_drilled"]])

# ---- broken shapes ----------------------------------------------------------------------------------------------------

case("bowtie_invalid", "result = extrude(make_face(Polyline((0, 0), (10, 10), (10, 0), (0, 10), close=True)), 5)\n",
     views='["iso"]', inspect=True)
case("inside_out", "result = Solid(Box(10, 10, 10).wrapped.Reversed())\n", views='["iso"]', inspect=True)
case("open_solid", "result = Solid(Shell(Box(10, 10, 10).faces()[:5]))\n", views='["iso"]', inspect=True)
case("inside_out_beside_good",
     "result = Compound(children=[Box(10, 10, 10), Solid((Pos(20, 0, 0) * Box(5, 5, 5)).wrapped.Reversed())])\n")
case("overlapping_bodies", "result = Compound(children=[Box(10, 10, 10), Pos(5, 0, 0) * Box(10, 10, 10)])\n",
     inspect=True)
case("children_without_labels_single", "result = Compound(children=[Box(10, 10, 10)])\n")

# ---- named sizes, the design card -------------------------------------------------------------------------------------

case("sizes", "A = 1\nB = -2.5  # minus\nC = 3 + 4\nD = True\nE = 'x'\n_F = 6\nG = H = 7\nI: int = 8\n"
     "J = 0x10  ##  hex, with a long note " + "n" * 100 + "\nK = 1_000 # ü\n"
     + "".join(f"S{i} = {i}\n" for i in range(32)) + "result = Box(1, 2, 3)\n", design=True)
case("design_cannot_be_written", "result = Box(3, 3, 3)\n", args=["--design", "{WORK}/no/such/dir/design.json"])
