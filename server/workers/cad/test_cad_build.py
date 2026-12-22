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
