"""Runs cad_build.py as the server does: a child process, JSON on the last stdout line, files in an out dir."""

import base64
import io
import json
import subprocess
import sys
from pathlib import Path

import numpy as np
import pytest
from PIL import Image

HERE = Path(__file__).resolve().parent
CLI = HERE / "cad_build.py"
EXAMPLE = HERE / "examples" / "bracket.py"


def run_cli(source: Path, out_dir: Path, *extra: str):
    return run_worker("--source", str(source), "--out-dir", str(out_dir), *extra)


def run_worker(*args):
    proc = subprocess.run(
        [sys.executable, str(CLI), *map(str, args)],
        capture_output=True,
        text=True,
        timeout=300,
    )
    lines = [line for line in proc.stdout.splitlines() if line.strip()]
    assert lines, f"no stdout; stderr: {proc.stderr[-2000:]}"
    return proc.returncode, json.loads(lines[-1]), proc


def write(tmp: Path, name: str, text: str) -> Path:
    path = tmp / name
    path.write_text(text)
    return path


def built(tmp: Path, name: str, text: str, *extra: str) -> dict:
    """Build a part from its source, which starts with the import everyone writes."""
    code, data, proc = run_cli(write(tmp, f"{name}.py", "from build123d import *\n" + text), tmp, *extra)
    assert code == 0, (data, proc.stderr[-2000:])
    return data


def picture_of(data) -> Image.Image:
    assert data["image"]["mime_type"] == "image/png"
    return Image.open(io.BytesIO(base64.b64decode(data["image"]["data"]))).convert("RGB")


def red_pixels(image) -> int:
    """Cut material is red, and nothing else in a picture without hole labels is."""
    r, g, b = np.moveaxis(np.asarray(image), -1, 0)
    return int(((r > 180) & (g < 110) & (b < 110)).sum())


def test_example_builds_and_exports(tmp_path):
    out = tmp_path / "out"
    code, data, proc = run_cli(EXAMPLE, out)
    assert code == 0, proc.stderr
    assert data["ok"] is True
    assert data["name"] == "bracket"
    assert Path(data["step"]) == out / "bracket.step" and Path(data["step"]).stat().st_size > 0
    assert Path(data["stl"]) == out / "bracket.stl" and Path(data["stl"]).stat().st_size > 0
    assert data["bbox"]["size"] == pytest.approx([40.0, 20.0, 30.0], abs=1e-6)
    assert data["bbox"]["min"] == pytest.approx([0.0, 0.0, 0.0], abs=1e-6)
    assert data["solids"] == 1
    assert data["valid"] is True
    assert data["watertight"] is True
    assert data["triangles"] > 0
    # Volume is about 3983 mm^3 (foot + upright - overlap - holes + fillet), so roughly 4.9 g upper bound.
    assert data["volume_mm3"] == pytest.approx(3983, rel=0.01)
    assert data["solid_mass_pla_g"] == pytest.approx(data["volume_mm3"] / 1000 * 1.24)
    assert data["warnings"] == []


def test_stdout_is_only_json_when_script_prints(tmp_path):
    src = write(
        tmp_path,
        "chatty.py",
        "print('hello from the agent script')\n"
        "from build123d import Box\n"
        "result = Box(10, 10, 10)\n",
    )
    code, data, proc = run_cli(src, tmp_path / "out")
    assert code == 0
    assert data["ok"] is True
    assert data["output"] == "hello from the agent script"
    assert len(proc.stdout.splitlines()) == 1


def test_prints_from_below_python_never_follow_the_json(tmp_path):
    # The CAD kernel prints through C's buffer, which empties at exit: `Text` with a missing font does this.
    kernel = "import ctypes\nctypes.CDLL(None).puts(b'kernel says hello')\n"
    data = built(tmp_path, "noisy", kernel + "result = Box(10, 10, 10)\n")
    assert data["output"] == "kernel says hello"
    late = "import atexit, ctypes\natexit.register(ctypes.CDLL(None).puts, b'late')\n"
    _, _, proc = run_cli(write(tmp_path, "late.py", late + "from build123d import Box\nresult = Box(1, 1, 1)\n"), tmp_path)
    assert len(proc.stdout.splitlines()) == 1


def test_syntax_error_reports_json(tmp_path):
    src = write(tmp_path, "broken.py", "from build123d import Box\nresult = Box(10, 10\n")
    code, data, _ = run_cli(src, tmp_path / "out")
    assert code == 1
    assert data["ok"] is False
    assert "SyntaxError" in data["error"]
    assert data["traceback_tail"]
    assert not (tmp_path / "out" / "broken.step").exists()


def test_no_result_asks_for_result_variable(tmp_path):
    src = write(
        tmp_path,
        "noresult.py",
        "from build123d import Box, Cylinder\na = Box(10, 10, 10)\nb = Cylinder(2, 5)\n",
    )
    code, data, _ = run_cli(src, tmp_path / "out")
    assert code == 1
    assert data["ok"] is False
    assert "result" in data["error"]


def test_single_module_level_shape_is_found_without_result(tmp_path):
    src = write(tmp_path, "single.py", "from build123d import Box\nmy_box = Box(5, 6, 7)\n")
    code, data, _ = run_cli(src, tmp_path / "out", "--name", "single_box")
    assert code == 0
    assert data["name"] == "single_box"
    assert data["bbox"]["size"] == pytest.approx([5, 6, 7], abs=1e-6)
    assert (tmp_path / "out" / "single_box.stl").exists()


def test_oversized_part_gets_bed_warning(tmp_path):
    src = write(tmp_path, "big.py", "from build123d import Box\nresult = Box(300, 10, 10)\n")
    code, data, _ = run_cli(src, tmp_path / "out")
    assert code == 0
    assert any("256" in w for w in data["warnings"])


def test_missing_source_reports_json(tmp_path):
    code, data, _ = run_cli(tmp_path / "nope.py", tmp_path / "out")
    assert code == 1
    assert data["ok"] is False
    assert "not found" in data["error"]


def test_timeout_is_enforced(tmp_path):
    src = write(tmp_path, "slow.py", "import time\ntime.sleep(30)\nfrom build123d import Box\nresult = Box(1, 1, 1)\n")
    code, data, _ = run_cli(src, tmp_path / "out", "--timeout-s", "1")
    assert code == 1
    assert data["ok"] is False
    assert "timed out" in data["error"]


def test_degenerate_triangles_are_not_watertight():
    import cad_build

    degenerate = [((0.0, 0.0, 0.0), (0.0, 0.0, 0.0), (0.0, 0.0, 0.0))]
    assert cad_build.mesh_is_watertight(degenerate) is False


PLATE = """
HOLES = [(-20, -10), (20, -10), (-20, 10), (20, 10)]
result = Box(60, 40, 6, align=(Align.CENTER, Align.CENTER, Align.MIN))
for x, y in HOLES:
    result -= Pos(x, y, 0) * Cylinder(1.7, 20)
result -= Pos(0, 0, 2) * Cylinder(4, 4, align=(Align.CENTER, Align.CENTER, Align.MIN))
result += Pos(0, 12, 6) * Cylinder(3, 5, align=(Align.CENTER, Align.CENTER, Align.MIN))
"""


def test_a_build_lists_its_holes_and_cylinders(tmp_path):
    data = built(tmp_path, "plate", PLATE)
    four, blind = data["holes"]
    assert four.startswith("4 x 3.4 mm through, 6 long: H1 x=-20 y=-10 z=0..6; ")
    assert blind.startswith("8 mm blind, opens +Z, 4 long: H5 x=0 y=0 z=2..6")
    assert data["cylinders"] == ["6 mm, 5 long: C1 x=0 y=12 z=6..11"]
    assert "change" not in data


def test_a_rebuild_says_what_changed_and_where(tmp_path):
    built(tmp_path, "plate", PLATE)
    assert built(tmp_path, "plate", PLATE)["change"]["same_shape"] is True

    # One screw hole moved by 1 mm and the pocket nearly gone: the bounding box, `valid` and `solids` cannot tell.
    faulty = PLATE.replace("(20, 10)]", "(21, 10)]").replace("Pos(0, 0, 2)", "Pos(0, 0, 5.8)")
    data = built(tmp_path, "plate", faulty)
    assert data["valid"] and data["solids"] == 1 and data["warnings"] == []
    change = data["change"]
    assert "hole 3.4 mm through, 6 long: x=20 y=10 z=0..6" in change["features_gone"]
    assert "hole 3.4 mm through, 6 long: x=21 y=10 z=0..6" in change["features_new"]
    filled = max(change["material_added"], key=lambda piece: piece["mm3"])
    assert filled["mm3"] == pytest.approx(3.14159 * 16 * 3.8, rel=0.01)
    assert filled["min"] == pytest.approx([-4, -4, 2], abs=0.1) and filled["max"] == pytest.approx([4, 4, 5.8], abs=0.1)


def test_a_failed_build_keeps_the_last_files_and_says_why(tmp_path):
    good = Path(built(tmp_path, "plate", PLATE)["step"]).read_bytes()
    checked = PLATE + "print('width', result.bounding_box().size.X)\nassert False, 'the slot must be 6.2 wide'\n"
    code, data, _ = run_cli(write(tmp_path, "plate.py", "from build123d import *\n" + checked), tmp_path)
    assert code == 1
    assert data["error"] == "AssertionError: the slot must be 6.2 wide"
    assert data["output"] == "width 60.0"
    assert "plate.py" in data["traceback_tail"] and "cad_build.py" not in data["traceback_tail"]
    assert (tmp_path / "plate.step").read_bytes() == good
    assert not list(tmp_path.glob(".cad-build-*"))


def test_walls_too_thin_to_print_are_warned_about(tmp_path):
    cup = "result = Box(30, 30, 20) - Pos({x}, 0, 2) * Box(26, 26, 20)\n"
    assert built(tmp_path, "cup", cup.format(x=0))["warnings"] == []
    (warning,) = built(tmp_path, "cup", cup.format(x=1.6))["warnings"]
    assert "0.4 mm at (14.8, " in warning


CASE = """
result = Box(50, 30, 12, align=(Align.CENTER, Align.CENTER, Align.MIN))
result -= Pos({x}, 0, 2) * Box(40.6, 20.6, 20, align=(Align.CENTER, Align.CENTER, Align.MIN))
"""
PHONE = "result = Pos(0, 0, 2) * Box(40, 20, 8, align=(Align.CENTER, Align.CENTER, Align.MIN))\n"


def test_inspect_measures_a_fit(tmp_path):
    phone = built(tmp_path, "phone", PHONE)["step"]

    def gaps(x):
        case = built(tmp_path, "case", CASE.format(x=x))["step"]
        code, data, proc = run_worker("inspect", "--file", case, "--against", phone)
        assert code == 0, proc.stderr
        (fit,) = data["fit"]
        return fit, {g["face"].split()[1]: g["gap_mm"] for g in fit["gaps"]}

    fit, found = gaps(0)
    assert fit["overlap_mm3"] == 0
    assert found["x=-20"] == found["x=20"] == found["y=-10"] == found["y=10"] == [0.3, 0.3]
    assert found["z=2"] == [0.0, 0.0], "it stands on the floor"

    fit, found = gaps(0.5)
    assert found["x=-20"] == [-0.2, -0.2] and found["x=20"] == [0.8, 0.8]
    assert fit["overlap_mm3"] == pytest.approx(0.2 * 20 * 8, rel=0.01)
    assert fit["overlaps_at"][0]["min"] == pytest.approx([-20, -10, 2], abs=0.01)


def test_inspect_reports_overhangs_and_what_changed_between_two_files(tmp_path):
    post = "result = Box(10, 10, 20, align=(Align.CENTER, Align.CENTER, Align.MIN))\n"
    old = built(tmp_path, "post", post)["step"]
    new = built(tmp_path, "ledge", post + "result += Pos(10, 0, 15) * Box(12, 10, 2)\n")["step"]
    code, data, _ = run_worker("inspect", "--file", new, "--compare-to", old)
    assert code == 0
    assert data["as_printed"]["bed_contact_mm2"] == pytest.approx(100, abs=0.1)
    (overhang,) = data["as_printed"]["overhangs"]
    assert overhang["kind"] == "flat ceiling" and overhang["area_mm2"] == pytest.approx(110, abs=0.2)
    assert overhang["min"] == pytest.approx([5, -5, 14], abs=0.01)
    assert data["change"]["material_removed"] == []
    assert data["change"]["material_added"][0]["mm3"] == pytest.approx(220, abs=0.1)


def test_pictures_show_the_part_and_the_inside_of_a_cut(tmp_path):
    hollow = "result = Box(20, 20, 20) - Box(16, 16, 16)\n"
    data = built(tmp_path, "hollow", hollow, "--views", '["iso"]')
    whole = picture_of(data)
    assert whole.size == (1000, 800) and red_pixels(whole) == 0

    def look(*extra):
        code, answer, proc = run_worker("look", "--file", data["step"], *extra)
        assert code == 0, proc.stderr
        return picture_of(answer)

    # The cut ring is 20^2 - 16^2 of 20^2, so 36% of the square the part fills in the picture.
    cut = look("--views", '["x=0"]')
    square = red_pixels(look("--views", '["x=-9"]'))
    assert red_pixels(cut) / square == pytest.approx(0.36, abs=0.02)
    assert look("--views", '["front", "x=0", "iso_below"]').size == (1480, 1200)
    # Zoomed in on a wall, there is nothing but cut material to see.
    near = look("--views", '["x=0"]', "--zoom", '{"at": [0, 9, 0], "size": 1.5}')
    assert red_pixels(near) > 2 * red_pixels(cut)


def test_a_view_that_does_not_exist_names_the_ones_that_do(tmp_path):
    step = built(tmp_path, "box", "result = Box(5, 5, 5)\n")["step"]
    for views in ('["sideways"]', '["w=3"]', "[]"):
        code, data, _ = run_worker("look", "--file", step, "--views", views)
        assert code == 1 and data["ok"] is False
    code, data, _ = run_worker("look", "--file", step, "--views", '["sideways"]')
    assert "iso_below" in data["error"] and "x=10" in data["error"]


def test_only_step_files_are_read(tmp_path):
    stl = built(tmp_path, "box", "result = Box(5, 5, 5)\n")["stl"]
    code, data, _ = run_worker("inspect", "--file", stl)
    assert code == 1 and "not a STEP file" in data["error"]


# ---- designs of several parts ----------------------------------------------------------------------------------------

ARM = """
post = Box(10, 10, 40, align=(Align.CENTER, Align.CENTER, Align.MIN))
post.label = "post"
arm = Box(30, 6, 6, align=(Align.MIN, Align.CENTER, Align.MIN))
arm.label = "arm"
placed = Pos(0, 0, 40) * arm
"""


def test_an_assembly_exports_each_part_as_it_is_printed(tmp_path):
    source = write(tmp_path, "hinged_box.py", (HERE / "examples" / "hinged_box.py").read_text())
    drawing = tmp_path / "design.json"
    code, data, proc = run_cli(source, tmp_path, "--design", str(drawing))
    assert code == 0, (data, proc.stderr[-2000:])
    assert data["warnings"] == [] and data["clashes"] == [] and "stl" not in data
    assert {p["name"]: p["count"] for p in data["parts"]} == {
        "box": 1, "lid": 1, "hinge pin": 1, "6 x 2 mm magnet": 2
    }
    files = {Path(p["stl"]) for p in data["parts"] if "stl" in p}
    assert files == {tmp_path / "parts" / f"{n}.stl" for n in ("box", "lid", "hinge-pin")}
    assert all(f.stat().st_size for f in files)
    assert data["plate"]["pieces"] == 3 and max(data["plate"]["size"][:2]) < 244
    # `print_as` lays the pin down, in the numbers and in the file.
    pin = next(p for p in data["parts"] if p["name"] == "hinge pin")
    assert pin["size"] == pytest.approx([64, 3, 3], abs=1e-3)

    shown = json.loads(drawing.read_text())
    assert [len(shown[k]) for k in ("kinds", "instances", "moves", "steps", "buy")] == [4, 5, 1, 4, 2]
    assert shown["buy"][0] == {"name": "6 x 2 mm magnet", "count": 2}
    assert {"name": "WALL", "value": 2.4, "note": "outer walls"} in shown["sizes"]
    magnets = [i for i in shown["instances"] if shown["kinds"][i["kind"]]["bought"]]
    assert len(magnets) == 2 and magnets[0]["kind"] == magnets[1]["kind"]
    for kind in shown["kinds"]:
        assert max(kind["triangles"]) == len(kind["positions"]) // 3 - 1
        assert len(kind["faces"]) == len(kind["face_names"]) and kind["faces"][0] == 0


def test_a_single_part_has_a_design_too(tmp_path):
    drawing = tmp_path / "design.json"
    built(tmp_path, "plate", "SIDE = 20\nresult = Box(SIDE, SIDE, 2)", "--design", str(drawing))
    shown = json.loads(drawing.read_text())
    assert [k["name"] for k in shown["kinds"]] == ["plate"]
    assert shown["sizes"] == [{"name": "SIDE", "value": 20}]
    assert len(shown["kinds"][0]["edges"]) == 12 * 6


def test_a_move_that_hits_something_is_reported(tmp_path):
    wall = 'wall = Pos(0, 25, 20) * Box(40, 4, 60)\nwall.label = "wall"\n'
    move = 'moves = [{"name": "Swing", "parts": [{"part": "arm", "turn": 90, "at": (0, 0, 0), "axis": (0, 0, 1)}]}]\n'
    data = built(tmp_path, "arm", ARM + wall + move + "result = Compound(children=[post, placed, wall])")
    assert len(data["clashes"]) == 1 and data["clashes"][0].startswith("Swing: arm and wall collide from ")
    # The other way round there is nothing in the way.
    data = built(tmp_path, "arm", ARM + wall + move.replace("90", "-90") + "result = Compound(children=[post, placed, wall])")
    assert data["clashes"] == []


def test_parts_that_overlap_at_rest_are_reported(tmp_path):
    data = built(tmp_path, "arm", ARM + "result = Compound(children=[post, Pos(0, 0, 38) * arm])")
    assert data["clashes"] == ["post and arm overlap: 60 mm3 at (2.5, 0, 39)"]


def test_motions_of_one_part_apply_in_order():
    sys.path.insert(0, str(HERE))
    from cad_build import moved

    turn = {"instances": [0], "during": [0, 1], "turn": 90, "axis": [0, 0, 1]}
    # The elbow at x=10 bends, then the whole arm swings about the shoulder at the origin.
    move = {"parts": [{**turn, "at": [10, 0, 0]}, {**turn, "at": [0, 0, 0]}]}
    hand = [20, 0, 0, 1]
    assert moved(move, 0, 1) @ hand == pytest.approx([-10, 10, 0, 1])
    assert moved(move, 0, 0) @ hand == pytest.approx(hand)
    late = {"parts": [{"instances": [0], "during": [0.5, 1], "slide": [0, 0, 8]}]}
    assert [float((moved(late, 0, t) @ hand)[2]) for t in (0.5, 0.75, 1)] == pytest.approx([0, 4, 8])
    frames = {"instances": [0], "during": [0, 1], "frames": [[0, 0, 0, 1, 0, 0, 0], [0, 0, 6, 0, 0, 0, 1]]}
    assert moved({"parts": [frames]}, 0, 1) @ hand == pytest.approx([-20, 0, 6, 1])


@pytest.mark.parametrize(
    "plan, says",
    [
        ('moves = [{"name": "Go", "parts": [{"part": "leg", "slide": (1, 0, 0)}]}]', "'leg' is not a part of `result`"),
        ('moves = [{"name": "Go", "parts": [{"part": "arm"}]}]', "needs `turn`"),
        ('moves = [{"name": "Go", "parts": [{"part": "arm", "turn": 9, "at": (0, 0, 0)}]}]', "`axis`: needs three numbers"),
        ('moves = [{"name": "Go", "parts": [{"part": "arm", "slid": (1, 0, 0)}]}]', "unknown 'slid'"),
        ('steps = [{"add": arm, "text": "Put it on"}]', "that Box is not a part of `result`"),
        ('steps = [{"add": "arm", "text": "a"}, {"add": "arm", "text": "b"}]', "already added in step 1"),
        ('steps = [{"add": "arm", "text": "' + "x" * 161 + '"}]', "1 to 160 characters"),
        ('buy = [{"name": "arm", "count": 0}]', "the design uses 1"),
        ('print_as = {"leg": Rot(0, 90, 0)}', "`print_as`: 'leg' is not a label"),
        ('post.label = "arm"', "two different parts are both labelled 'arm'"),
    ],
)
def test_a_wrong_plan_says_what_is_wrong(tmp_path, plan, says):
    text = "from build123d import *\n" + ARM + plan + "\nresult = Compound(children=[post, placed])"
    code, data, _ = run_cli(write(tmp_path, "arm.py", text), tmp_path)
    assert code == 1 and says in data["error"], data
    assert not (tmp_path / "parts").exists()


def test_variables_that_only_share_a_name_are_left_alone(tmp_path):
    data = built(tmp_path, "arm", "steps = 12\nmoves = [1, 2]\n" + ARM + "result = Compound(children=[post, placed])")
    assert "steps" not in data and "moves" not in data


def test_parts_left_out_or_left_over_are_warned_about(tmp_path):
    (tmp_path / "parts").mkdir()
    (tmp_path / "parts" / "old.stl").write_text("")
    rod = 'rod = Pos(0, 0, 60) * Cylinder(1, 40)\nrod.label = "rod"\nsteps = [{"add": post, "text": "Stand it up."}]\n'
    data = built(tmp_path, "arm", ARM + rod + "result = Compound(children=[post, placed, rod])")
    text = "\n".join(data["warnings"])
    assert "in no step: 1 x arm, 1 x rod" in text
    assert "rod: it would print standing up, 40 mm tall" in text
    assert "left from an earlier build, not part of this one: parts/old.stl" in text


def test_the_printed_parts_come_as_one_plate_too(tmp_path):
    source = ARM + "result = Compound(children=[post, placed, Pos(0, 20, 0) * arm])"
    data = built(tmp_path, "arm", source)
    plate = data["plate"]
    assert plate["pieces"] == 3 and Path(plate["stl"]) == tmp_path / "arm-plate.stl"
    sys.path.insert(0, str(HERE))
    from cad_build import lay_out, mesh_is_watertight, mesh_volume, read_stl_triangles

    triangles = read_stl_triangles(Path(plate["stl"]))
    # Side by side on z=0: touching pieces would share edges and pieces inside each other would not add up.
    assert mesh_is_watertight(triangles)
    assert mesh_volume(triangles) == pytest.approx(4000 + 2 * 1080, rel=1e-4)
    assert min(c[2] for t in triangles for c in t) == 0

    boxes = [(100, 50), (100, 40), (100, 90), (30, 30)]
    corners = lay_out(boxes)
    for i, (a, p) in enumerate(zip(boxes, corners)):
        assert max(p[0] + a[0], p[1] + a[1]) <= 244
        for b, q in list(zip(boxes, corners))[:i]:
            assert p[0] >= q[0] + b[0] or q[0] >= p[0] + a[0] or p[1] >= q[1] + b[1] or q[1] >= p[1] + a[1]
    assert lay_out([(200, 200), (100, 100)]) is None

    # A design that becomes one part again leaves the old plate behind, and says so.
    data = built(tmp_path, "arm", ARM + "result = post")
    assert any("arm-plate.stl" in w for w in data["warnings"])


def test_unlabelled_bodies_are_still_one_part(tmp_path):
    data = built(tmp_path, "two", "result = Compound(children=[Box(5, 5, 5), Pos(20, 0, 0) * Box(5, 5, 5)])")
    assert Path(data["stl"]).name == "two.stl" and "parts" not in data
    assert any("give every child a `label`" in w for w in data["warnings"])
