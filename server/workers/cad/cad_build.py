#!/usr/bin/env python3
"""The CAD worker: build an agent-written build123d part, measure finished parts and draw them.

    python cad_build.py --source /abs/part.py --out-dir /abs/dir [--name part] [--views '["iso"]'] [--timeout-s 120]
                        [--design /abs/design.json]
    python cad_build.py inspect --file /abs/part.step [--against /abs/phone.step ...] [--compare-to /abs/old.step]
    python cad_build.py look --file /abs/part.step --views '["iso", "x=0"]' [--with /abs/phone.step ...] [--zoom JSON]

The source runs with its directory as cwd. Its result is the module-level variable `result`, else `part`, else the
single Part/Compound/Solid (or BuildPart) defined at module level. Writes <name>.step and <name>.stl into out-dir. A
Compound whose children have labels is an assembly: each different part gets its own parts/<part>.stl instead, and the
source may say how it moves and goes together (see "assemblies" below). `--design` also writes what the design card draws.
stdout carries exactly one JSON object as its last line. What the script prints comes back as `output`.

One file on purpose: an installed updater copies the worker's files by name, so a second module would be missing after
the first update to a release that has it.
"""

import argparse
import ast
import base64
import contextlib
import ctypes
import io
import json
import math
import os
import re
import runpy
import signal
import struct
import subprocess
import sys
import tempfile
import time
import traceback
from collections import Counter
from pathlib import Path

import numpy as np

PLA_DENSITY_G_PER_CM3 = 1.24
BED_MM = 256.0
MIN_DIM_MM = 0.4
STL_TOLERANCE_MM = 0.01
STL_ANGULAR_TOLERANCE_RAD = 0.1
NAME_RE = re.compile(r"^[A-Za-z0-9_][A-Za-z0-9_.-]{0,99}$")
OUTPUT_CHARS = 4000
COMPARE_TIMEOUT_S = 25


class BuildError(Exception):
    """A failure the agent can act on; its message goes back verbatim."""


def _on_alarm(signum, frame):
    # Raised between Python bytecodes; a long OCC call finishes before the timeout takes effect.
    raise BuildError("timed out (the --timeout-s limit was reached)")


@contextlib.contextmanager
def printing_to(file):
    """Send fd 1 to `file`: what Python prints and what the kernel prints below Python."""
    sys.stdout.flush()
    saved, stdout = os.dup(1), sys.stdout
    os.dup2(file.fileno(), 1)
    try:
        yield
    finally:
        sys.stdout.flush()
        sys.stdout = stdout
        ctypes.CDLL(None).fflush(None)
        os.dup2(saved, 1)
        os.close(saved)


def _shape_types():
    from build123d import BuildPart, Compound, Part, Solid

    return BuildPart, (Part, Compound, Solid)


def _as_shape(value):
    """Return the Part/Compound/Solid for value, or None if it is not a shape."""
    BuildPart, shape_types = _shape_types()
    if isinstance(value, BuildPart):
        value = value.part
    return value if isinstance(value, shape_types) else None


def find_result(namespace):
    for key in ("result", "part"):
        if key in namespace:
            shape = _as_shape(namespace[key])
            if shape is None:
                raise BuildError(
                    f"`{key}` is {type(namespace[key]).__name__}, not a build123d Part, Compound or Solid"
                )
            return shape
    BuildPart, shape_types = _shape_types()
    found = {}
    for key, value in namespace.items():
        if key.startswith("_"):
            continue
        shape = _as_shape(value)
        if shape is not None:
            found[id(shape)] = shape
    if len(found) == 1:
        return next(iter(found.values()))
    if not found:
        raise BuildError("no result found: assign the final shape to a module-level variable named `result`")
    raise BuildError(
        f"{len(found)} shapes at module level and none named `result`: assign the final shape to `result`"
    )


def run_source(source: Path, printed):
    """Execute the agent's file and return the result shape and the file's variables. What it prints goes to the file
    `printed`. Raises BuildError or any exception it raised."""
    os.chdir(source.parent)
    sys.path.insert(0, str(source.parent))
    with printing_to(printed):
        namespace = runpy.run_path(str(source), run_name="__main__")
        return find_result(namespace), namespace


def printed_text(printed) -> str:
    """The end of what the script printed."""
    size = printed.seek(0, os.SEEK_END)
    printed.seek(max(0, size - 4 * OUTPUT_CHARS))
    text = re.sub(r"\x1b\[[0-9;]*m", "", printed.read().decode("utf-8", errors="replace")).strip()
    return text if len(text) <= OUTPUT_CHARS else "..." + text[-OUTPUT_CHARS:]


def read_stl_triangles(path: Path):
    """Return a list of triangles, each a tuple of three (x, y, z) tuples. Handles binary and ASCII STL."""
    data = path.read_bytes()
    if len(data) >= 84:
        (count,) = struct.unpack_from("<I", data, 80)
        if len(data) == 84 + 50 * count:
            triangles = []
            offset = 84
            for _ in range(count):
                vals = struct.unpack_from("<12f", data, offset)
                triangles.append(
                    (tuple(vals[3:6]), tuple(vals[6:9]), tuple(vals[9:12]))
                )
                offset += 50
            return triangles
    triangles, verts = [], []
    for line in data.decode("ascii", errors="replace").splitlines():
        parts = line.split()
        if len(parts) == 4 and parts[0] == "vertex":
            verts.append(tuple(float(v) for v in parts[1:]))
            if len(verts) == 3:
                triangles.append(tuple(verts))
                verts = []
    return triangles


def mesh_is_watertight(triangles) -> bool:
    """Every undirected edge must be shared by exactly two triangles. Vertices are matched after rounding."""
    if not triangles:
        return False
    key = lambda v: tuple(round(c, 5) for c in v)  # noqa: E731
    edges = Counter()
    for a, b, c in triangles:
        ka, kb, kc = key(a), key(b), key(c)
        for u, v in ((ka, kb), (kb, kc), (kc, ka)):
            if u == v:
                continue  # degenerate edge
            edges[(u, v) if u < v else (v, u)] += 1
    return bool(edges) and all(n == 2 for n in edges.values())


def mesh_volume(triangles) -> float:
    corners = np.array(triangles, float).reshape(-1, 3, 3)
    return float(np.einsum("ij,ij->i", corners[:, 0], np.cross(corners[:, 1], corners[:, 2])).sum() / 6)


def measure(shape, stl_path: Path, name: str, step_path: Path):
    bb = shape.bounding_box()
    mn, mx = _point(bb.min, 4), _point(bb.max, 4)
    size = _point(bb.size, 4)
    volume = float(shape.volume)
    area = float(shape.area)
    solids = len(shape.solids())
    valid = bool(shape.is_valid)
    triangles = read_stl_triangles(stl_path)
    watertight = mesh_is_watertight(triangles)

    warnings = []
    if not valid:
        warnings.append("shape is not valid (build123d is_valid is false); check for self-intersections or bad booleans")
    if not watertight:
        warnings.append("STL mesh is not watertight: some edges are not shared by exactly two triangles")
    if solids > 1:
        warnings.append(f"{solids} solids: the part is several disconnected bodies")
    if any(s.volume < 0 for s in shape.solids()):
        warnings.append("a solid is inside out (negative volume): a boolean failed; build that feature another way")
    elif watertight and abs(mesh_volume(triangles) - volume) > max(1.0, 0.01 * volume):
        warnings.append(
            f"the STL holds {mesh_volume(triangles):.0f} mm3 but the solid {volume:.0f} mm3: they are not the same part"
        )
    if max(size) > BED_MM:
        warnings.append(f"a bounding box dimension exceeds the {BED_MM:g} mm print bed (max {max(size):.2f} mm)")
    if min(size) < MIN_DIM_MM:
        warnings.append(f"a bounding box dimension is under {MIN_DIM_MM:g} mm (min {min(size):.3f} mm)")

    return {
        "ok": True,
        "name": name,
        "step": str(step_path),
        "stl": str(stl_path),
        "bbox": {"min": mn, "max": mx, "size": size},
        "volume_mm3": volume,
        "area_mm2": area,
        "solids": solids,
        "valid": valid,
        "watertight": watertight,
        "triangles": len(triangles),
        # Upper bound: a solid part at PLA density, no infill or walls.
        "solid_mass_pla_g": volume / 1000.0 * PLA_DENSITY_G_PER_CM3,
        "warnings": warnings,
    }

# ---- reading geometry ------------------------------------------------------------------------------------------------
# Everything below reads finished geometry. Numbers come from the exact surfaces; only pictures and overhangs use a mesh.


def _xyz(p):
    return np.array([p.X(), p.Y(), p.Z()])


def _pnt(v):
    from OCP.gp import gp_Pnt

    return gp_Pnt(*map(float, v))


def _dir(v):
    from OCP.gp import gp_Dir

    return gp_Dir(*map(float, v))


def _num(x, digits=3):
    text = f"{x:.{digits}f}".rstrip("0").rstrip(".")
    return "0" if text in ("-0", "") else text


def _point(v, digits=2):
    return [round(float(c), digits) + 0.0 for c in v]


def _at(v):
    return "(" + ", ".join(_num(c, 2) for c in v) + ")"


def _axis_name(a):
    for i, name in enumerate("XYZ"):
        if abs(a[i]) > 0.99999:
            return name
    return _at(a)


def load_step(path: Path):
    from build123d import import_step

    if path.suffix.lower() not in (".step", ".stp"):
        raise BuildError(f"{path.name} is not a STEP file; `cad_build` writes one next to the part's source")
    shape = import_step(str(path))
    if not shape.solids():
        raise BuildError(f"{path.name} contains no solid")
    return shape


def _surface(face):
    from OCP.BRepAdaptor import BRepAdaptor_Surface

    return BRepAdaptor_Surface(face.wrapped)


def _normal(surface, reversed_, u, v):
    """The point at (u, v) and the unit normal pointing out of the material, or None where it is undefined."""
    from OCP.gp import gp_Pnt, gp_Vec

    p, du, dv = gp_Pnt(), gp_Vec(), gp_Vec()
    surface.D1(u, v, p, du, dv)
    n = np.cross(_xyz(du), _xyz(dv))
    length = np.linalg.norm(n)
    if length < 1e-12:
        return None
    return _xyz(p), (-n if reversed_ else n) / length


def _reversed(face):
    from OCP.TopAbs import TopAbs_REVERSED

    return face.wrapped.Orientation() == TopAbs_REVERSED


def _samples(face, n):
    """Up to n x n (point, outward normal) pairs spread over a face, on its exact surface."""
    from OCP.BRepClass import BRepClass_FaceClassifier
    from OCP.BRepTools import BRepTools
    from OCP.gp import gp_Pnt2d
    from OCP.TopAbs import TopAbs_IN

    surface, flipped = _surface(face), _reversed(face)
    u0, u1, v0, v1 = BRepTools.UVBounds_s(face.wrapped)
    if not all(abs(x) < 1e6 for x in (u0, u1, v0, v1)):
        return
    inside = BRepClass_FaceClassifier()
    for i in range(n):
        for j in range(n):
            u, v = u0 + (u1 - u0) * (i + 0.5) / n, v0 + (v1 - v0) * (j + 0.5) / n
            inside.Perform(face.wrapped, gp_Pnt2d(u, v), 1e-6)
            if inside.State() == TopAbs_IN and (sample := _normal(surface, flipped, u, v)):
                yield sample


class Rays:
    """Exact distances along a line to a shape's surface."""

    def __init__(self, shape):
        from OCP.IntCurvesFace import IntCurvesFace_ShapeIntersector

        self.hits = IntCurvesFace_ShapeIntersector()
        self.hits.Load(shape.wrapped, 1e-6)

    def first(self, start, direction, limit):
        """(distance, outward normal there, which face) of the nearest surface; None if there is none in `limit`."""
        from build123d import Face
        from OCP.gp import gp_Lin

        self.hits.PerformNearest(gp_Lin(_pnt(start), _dir(direction)), 1e-5, limit)
        if not self.hits.IsDone() or self.hits.NbPnt() == 0:
            return None
        face = Face(self.hits.Face(1))
        hit = _normal(_surface(face), _reversed(face), self.hits.UParameter(1), self.hits.VParameter(1))
        return self.hits.WParameter(1), None if hit is None else hit[1], hash(face)


class Inside:
    """Is a point in the material?"""

    def __init__(self, shape):
        from OCP.BRepClass3d import BRepClass3d_SolidClassifier

        self.solids = [BRepClass3d_SolidClassifier(s.wrapped) for s in shape.solids()]

    def __call__(self, point):
        from OCP.TopAbs import TopAbs_IN

        for solid in self.solids:
            solid.Perform(_pnt(point), 1e-6)
            if solid.State() == TopAbs_IN:
                return True
        return False


# ---- round features --------------------------------------------------------------------------------------------------


class Round:
    """One cylindrical or conical surface about an axis; the kernel's separate faces of it are merged.

    `axis` is the direction with its first non-zero component positive, `foot` the axis' point nearest the origin, and
    `lo`..`hi` the extent along the axis, so features on the same line can be compared.
    """

    def __init__(self, axis, foot, lo, hi, d_lo, d_hi, concave, turns):
        self.axis, self.foot, self.lo, self.hi = axis, foot, lo, hi
        self.d_lo, self.d_hi, self.concave, self.turns = d_lo, d_hi, concave, turns
        self.line = tuple(np.round(np.concatenate([axis, foot]), 3) + 0.0)  # equal for features on one axis

    @property
    def sweep(self):
        covered = int(self.turns.sum())
        return covered if covered == 360 else covered - 1  # both ends reach into a degree

    @property
    def full(self):
        return self.sweep >= 350  # some kernels leave a sliver at the seam


def rounds(shape):
    from build123d import GeomType

    found = {}
    for face in shape.faces():
        if face.geom_type not in (GeomType.CYLINDER, GeomType.CONE):
            continue
        surface = _surface(face)
        u0, u1 = surface.FirstUParameter(), surface.LastUParameter()
        v0, v1 = surface.FirstVParameter(), surface.LastVParameter()
        middle = _normal(surface, _reversed(face), (u0 + u1) / 2, (v0 + v1) / 2)
        if middle is None:
            continue
        if face.geom_type == GeomType.CYLINDER:
            form = surface.Cylinder()
            step, d0, d1 = 1.0, 2 * form.Radius(), 2 * form.Radius()
        else:
            form = surface.Cone()
            half = form.SemiAngle()
            step = math.cos(half)
            d0, d1 = (2 * abs(form.RefRadius() + v * math.sin(half)) for v in (v0, v1))
        frame = form.Position()
        origin, along = _xyz(frame.Location()), _xyz(frame.Direction())
        lead = along[np.argmax(np.abs(along) > 1e-6)]
        axis = along * np.sign(lead)
        foot = origin - (origin @ axis) * axis
        a, b = (origin @ axis + v * step * (along @ axis) for v in (v0, v1))
        if a > b:
            a, b, d0, d1 = b, a, d1, d0
        point, normal = middle
        radial = point - foot
        concave = normal @ (radial - (radial @ axis) * axis) < 0

        # Which degrees around the axis this face covers, in a frame every face on this axis shares.
        u = np.linspace(u0, u1, 721)
        out = np.outer(np.cos(u), _xyz(frame.XDirection())) + np.outer(np.sin(u), _xyz(frame.YDirection()))
        e1 = np.cross(axis, [0, 0, 1] if abs(axis[2]) < 0.9 else [1, 0, 0])
        e1 /= np.linalg.norm(e1)
        turns = np.zeros(360, bool)
        turns[np.floor(np.degrees(np.arctan2(out @ np.cross(axis, e1), out @ e1))).astype(int) % 360] = True

        one = Round(axis, foot, a, b, d0, d1, bool(concave), turns)
        key = (one.line, one.concave, face.geom_type, round(d0, 3), round(d1, 3) if step != 1 else 0)
        for other in found.setdefault(key, []):
            if one.lo <= other.hi + 1e-3 and other.lo <= one.hi + 1e-3:
                other.lo, other.hi = min(one.lo, other.lo), max(one.hi, other.hi)
                other.turns = other.turns | one.turns
                break
        else:
            found[key].append(one)
    return [r for group in found.values() for r in group]


class Feature:
    """A hole or a cylinder: round surfaces stacked end to end on one axis (a counterbore is one hole)."""

    def __init__(self, first):
        self.steps, self.id = [first], ""
        self.axis, self.foot = first.axis, first.foot
        self.opens_lo = self.opens_hi = self.core = False

    lo = property(lambda self: self.steps[0].lo)
    hi = property(lambda self: self.steps[-1].hi)

    def at(self, t):
        return self.foot + t * self.axis

    def size(self):
        straight = [s.d_lo for s in self.steps if abs(s.d_lo - s.d_hi) < 1e-6]
        return min(straight or [min(s.d_lo, s.d_hi) for s in self.steps])

    def shape_text(self):
        """What it is, without where it is."""
        name = _axis_name(self.axis)
        text = f"{_num(self.size())} mm"
        if len(self.steps) == 1 and abs(self.steps[0].d_lo - self.steps[0].d_hi) >= 1e-6:
            text = f"cone {_num(self.steps[0].d_lo)} to {_num(self.steps[0].d_hi)} mm"
        if self.steps[0].sweep < 350:
            text += f" part-round ({self.steps[0].sweep} deg)"
        if self.steps[0].concave:
            up, down = (f"+{name}", f"-{name}") if len(name) == 1 else (f"along {name}", f"against {name}")
            if self.core:
                text += " ring around a core"
            elif self.opens_lo and self.opens_hi:
                text += " through"
            elif self.opens_lo or self.opens_hi:
                text += f" blind, opens {up if self.opens_hi else down}"
            else:
                text += " closed at both ends"
        text += f", {_num(self.hi - self.lo)} long"
        if len(self.steps) > 1:
            parts = [
                (_num(s.d_lo) if abs(s.d_lo - s.d_hi) < 1e-6 else f"{_num(s.d_lo)} to {_num(s.d_hi)}")
                + f" mm for {_num(s.hi - s.lo)}"
                for s in self.steps
            ]
            text += f" (from the -{name} end: " + ", then ".join(parts) + ")" if len(name) == 1 else (
                " (" + ", then ".join(parts) + ")"
            )
        return text

    def place_text(self):
        name = _axis_name(self.axis)
        if len(name) > 1:
            return f"from {_at(self.at(self.lo))} to {_at(self.at(self.hi))}"
        i = "XYZ".index(name)
        others = [f"{'xyz'[j]}={_num(self.foot[j], 2)}" for j in range(3) if j != i]
        return f"{' '.join(others)} {'xyz'[i]}={_num(self.lo, 2)}..{_num(self.hi, 2)}"


def features(shape):
    """The holes and outside cylinders, each with an id (H1, C1), and how many other rounded faces there are."""
    all_rounds = rounds(shape)
    # A bore with a flat and the ends of a slot are not full circles, but a fit depends on them as on a hole.
    kept = [r for r in all_rounds if r.full or (r.concave and r.sweep >= 170 and r.d_lo == r.d_hi)]
    inside, on_line = Inside(shape), {}
    for r in sorted(kept, key=lambda r: r.lo):
        stacks = on_line.setdefault((r.line, r.concave, r.full), [])
        for f in stacks:
            if abs(f.steps[-1].hi - r.lo) < 1e-3:
                f.steps.append(r)
                break
        else:
            stacks.append(Feature(r))
    found = [f for stacks in on_line.values() for f in stacks]
    for f in found:
        if f.steps[0].concave:
            f.opens_lo, f.opens_hi = not inside(f.at(f.lo - 0.01)), not inside(f.at(f.hi + 0.01))
            f.core = inside(f.at((f.lo + f.hi) / 2))
    found.sort(key=lambda f: (f.shape_text(), *np.round(f.at(f.lo), 3)))
    for letter, concave in (("H", True), ("C", False)):
        for i, f in enumerate([f for f in found if f.steps[0].concave == concave], 1):
            f.id = f"{letter}{i}"
    corners = Counter(
        f"{'inside' if r.concave else 'outside'} R{_num(r.d_lo / 2)}"
        for r in all_rounds
        if r not in kept and abs(r.d_lo - r.d_hi) < 1e-6
    )
    return found, dict(corners.most_common(12))


def feature_lines(found, letter, limit=24):
    """One line per kind of feature: `2 x 3.4 mm through, 3 long; H1 x=10 y=10 z=0..3; H2 ...`."""
    groups = {}
    for f in found:
        if f.id.startswith(letter):
            groups.setdefault(f.shape_text(), []).append(f)
    lines = []
    for text, group in groups.items():
        places = [f"{f.id} {f.place_text()}" for f in group[:limit]]
        if len(group) > limit:
            places.append(f"and {len(group) - limit} more")
        lines.append((f"{len(group)} x " if len(group) > 1 else "") + text + ": " + "; ".join(places))
    return lines[:limit] + ([f"and {len(lines) - limit} more kinds"] if len(lines) > limit else [])


# ---- walls, overhangs, fits ------------------------------------------------------------------------------------------

LINE_MM = 0.4
THIN_WALL_MM = 2 * LINE_MM


def thin_walls(shape, limit=8.0, budget=4000):
    """The thinnest places found, thinnest first: (mm, middle of the wall, direction through it), one per pair of
    faces. Sampled, so a thin spot between samples can be missed. Only opposite, roughly parallel surfaces count as
    a wall: every sharp edge gets thin at its tip."""
    rays, faces, walls = Rays(shape), shape.faces(), {}
    per_face = max(2, min(9, int(math.sqrt(budget / max(1, len(faces))))))
    for face in faces:
        for point, normal in _samples(face, per_face):
            hit = rays.first(point - 1e-4 * normal, -normal, limit)
            if hit is None or hit[1] is None or hit[1] @ normal > -0.9:
                continue
            thickness, middle = hit[0] + 1e-4, point - normal * hit[0] / 2
            key = frozenset((hash(face), hit[2]))
            if key not in walls or thickness < walls[key][0]:
                walls[key] = (thickness, middle, normal)
    return sorted(walls.values(), key=lambda w: w[0])


def too_thin(wall):
    """Standing walls need two lines of a 0.4 mm nozzle; a lying skin needs two layers."""
    thickness, _, normal = wall
    return thickness < (0.4 if abs(normal[2]) > 0.7 else THIN_WALL_MM) - 1e-3


def triangles_of(shape, tolerance, angle=0.2):
    """The mesh as (triangles n x 3 x 3, face number of each)."""
    from OCP.BRep import BRep_Tool
    from OCP.BRepMesh import BRepMesh_IncrementalMesh
    from OCP.TopLoc import TopLoc_Location

    BRepMesh_IncrementalMesh(shape.wrapped, tolerance, False, angle, True)
    out, owner = [], []
    for number, face in enumerate(shape.faces()):
        where = TopLoc_Location()
        mesh = BRep_Tool.Triangulation_s(face.wrapped, where)
        if mesh is None:
            continue
        move = where.Transformation()
        nodes = np.array([_xyz(mesh.Node(i).Transformed(move)) for i in range(1, mesh.NbNodes() + 1)])
        index = np.array([mesh.Triangle(i).Get() for i in range(1, mesh.NbTriangles() + 1)]) - 1
        if _reversed(face):
            index = index[:, ::-1]
        out.append(nodes[index])
        owner.append(np.full(len(index), number))
    return np.concatenate(out), np.concatenate(owner)


def printability(shape):
    """How the part sits on the bed and what hangs over, printed as modelled (Z up)."""
    corners, owner = triangles_of(shape, 0.05)
    cross = np.cross(corners[:, 1] - corners[:, 0], corners[:, 2] - corners[:, 0])
    size = np.linalg.norm(cross, axis=1)
    keep = size > 1e-12
    corners, owner, area = corners[keep], owner[keep], size[keep] / 2
    normals = cross[keep] / size[keep][:, None]
    floor = corners[:, :, 2].min()
    on_bed = (corners[:, :, 2].max(axis=1) < floor + 0.01) & (normals[:, 2] < -0.99)
    # 1 degree of slack, so a wall drawn at exactly 45 degrees is not an overhang.
    hanging = ~on_bed & (normals[:, 2] < -math.sin(math.radians(46)))
    faces, overhangs = shape.faces(), []
    for number in np.unique(owner[hanging]):
        mine = hanging & (owner == number)
        total = area[mine].sum()
        surface = _surface(faces[number])
        small_bore = "Cylinder" in str(surface.GetType()) and surface.Cylinder().Radius() <= 5
        if total < 1 or small_bore:
            continue
        points = corners[mine].reshape(-1, 3)
        overhangs.append(
            {
                "area_mm2": round(float(total), 1),
                "kind": "flat ceiling" if normals[mine][:, 2].max() < -0.999 else "slope under 45 degrees",
                "min": _point(points.min(axis=0)),
                "max": _point(points.max(axis=0)),
            }
        )
    overhangs.sort(key=lambda o: -o["area_mm2"])
    out = {"bed_contact_mm2": round(float(area[on_bed].sum()), 1), "overhangs": overhangs[:8]}
    if len(overhangs) > 8:
        out["more_overhangs"] = len(overhangs) - 8
    walls = thin_walls(shape)
    out["thinnest_walls"] = [{"mm": round(float(t), 3), "at": _point(p)} for t, p, _ in walls[:4]]
    return out


def flats(shape, limit=14):
    """The flat faces square to each axis, as `z=3 faces +Z, 640 mm2`: the part's steps, exactly."""
    from build123d import GeomType

    levels = Counter()
    for face in shape.faces().filter_by(GeomType.PLANE):
        surface = _surface(face)
        u, v = surface.FirstUParameter(), surface.FirstVParameter()
        point, normal = _normal(surface, _reversed(face), u, v)
        for i in range(3):
            if abs(normal[i]) > 0.99999:
                levels[i, round(float(point[i]), 3) + 0.0, "+" if normal[i] > 0 else "-"] += face.area
    out = {}
    for i, name in enumerate("xyz"):
        mine = sorted(((k, a) for k, a in levels.items() if k[0] == i), key=lambda x: -x[1])
        lines = [f"{name}={_num(k[1])} faces {k[2]}{name.upper()}, {_num(a, 1)} mm2" for k, a in sorted(mine[:limit])]
        out[name] = lines + ([f"and {len(mine) - limit} smaller"] if len(mine) > limit else [])
    return out


def _pieces(shape, limit=6):
    """Volume and place of each separate solid, largest first."""
    solids = [] if shape is None else [s for s in _solids(shape) if abs(s.volume) > 1e-3]
    solids.sort(key=lambda s: -abs(s.volume))
    out = []
    for s in solids[:limit]:
        box = s.bounding_box()
        out.append({"mm3": round(abs(s.volume), 3), "min": _point(box.min), "max": _point(box.max)})
    if len(solids) > limit:
        out.append({"more": len(solids) - limit})
    return sum(abs(s.volume) for s in solids), out


def _solids(shape):
    return [s for x in shape for s in x.solids()] if isinstance(shape, list) else shape.solids()


def _face_name(face):
    from build123d import GeomType

    surface = _surface(face)
    if face.geom_type == GeomType.PLANE:
        u, v = surface.FirstUParameter(), surface.FirstVParameter()
        point, normal = _normal(surface, _reversed(face), u, v)
        for i in range(3):
            if abs(normal[i]) > 0.99999:
                return f"flat {'xyz'[i]}={_num(point[i], 2)} facing {'+' if normal[i] > 0 else '-'}{'XYZ'[i]}"
        return f"flat facing {_at(normal)}"
    if face.geom_type == GeomType.CYLINDER:
        form = surface.Cylinder()
        axis, origin = _xyz(form.Axis().Direction()), _xyz(form.Axis().Location())
        name = _axis_name(axis)
        where = [f"{'xyz'[i]}={_num(origin[i], 2)}" for i in range(3) if "XYZ"[i] != name] if len(name) == 1 else []
        return f"round {_num(2 * form.Radius())} mm along {name} {' '.join(where)}".rstrip()
    return f"{face.geom_type.name.lower()} surface near {_at(face.center())}"


GAP_LIMIT_MM = 5.0
TOUCH_MM = 1e-3


def fit(part, other):
    """How a part sits against another body where both are drawn: shared volume, and the gap from each face of `other`,
    measured square to that face (negative: the part is that deep inside it)."""
    volume, pieces = _pieces(part & other) if _boxes_meet(part, other) else (0.0, [])
    rays, in_part, gaps = Rays(part), Inside(part), []
    for face in sorted(other.faces(), key=lambda f: -f.area)[:60]:
        found, tried = [], 0
        for point, normal in _samples(face, 7):
            tried += 1
            if in_part(point):
                hit = rays.first(point, -normal, GAP_LIMIT_MM)
                found += [-hit[0]] if hit else []
                continue
            # From just behind the face, or a part that touches it would be passed over.
            hit = rays.first(point - TOUCH_MM * normal, normal, GAP_LIMIT_MM + TOUCH_MM)
            found += [hit[0] - TOUCH_MM] if hit else []
        if found:
            gaps.append(
                {
                    "face": _face_name(face),
                    "gap_mm": [round(min(found), 3) + 0.0, round(max(found), 3) + 0.0],
                    "covered": f"{round(100 * len(found) / tried)}%",
                }
            )
    gaps.sort(key=lambda g: g["gap_mm"][0])
    out = {"overlap_mm3": round(volume, 3)}
    if pieces:
        out["overlaps_at"] = pieces
    elif gaps and gaps[0]["gap_mm"][0] < -0.01:
        out["note"] = "the overlap could not be worked out, but the negative gaps show there is one"
    elif not gaps:
        out["nearest_mm"] = round(part.distance_to(other), 3)
    out["gaps"] = gaps[:24]
    if len(gaps) > 24:
        out["more_gaps"] = len(gaps) - 24
    return out


def _boxes_meet(a, b):
    a, b = a.bounding_box(), b.bounding_box()
    return all(lo <= hi for lo, hi in zip([*a.min, *b.min], [*b.max, *a.max]))


def compare(old, new):
    """What changed from one solid to another, and where."""
    before, after = float(old.volume), float(new.volume)
    out = {"volume_mm3": [round(before, 2), round(after, 2)]}
    (added, added_at), (removed, removed_at) = _pieces(_minus(new, old)), _pieces(_minus(old, new))
    # The kernel's booleans can fail without saying so; the volumes have to add up.
    if abs(before + added - removed - after) > max(0.01, 1e-4 * max(abs(before), abs(after))):
        out["note"] = "where it changed could not be worked out reliably; compare the numbers and look at both"
    elif not added_at and not removed_at:
        out["same_shape"] = True
        return out
    else:
        out["material_added"] = added_at
        out["material_removed"] = removed_at
    was, now = (
        Counter(
            f"{'hole' if f.steps[0].concave else 'cylinder'} {f.shape_text()}: {f.place_text()}"
            for f in features(shape)[0]
        )
        for shape in (old, new)
    )
    for name, delta in (("features_gone", was - now), ("features_new", now - was)):
        if lines := list(delta):
            out[name] = lines[:12] + ([f"and {len(lines) - 12} more"] if len(lines) > 12 else [])
    return out


def _minus(a, b):
    return a - b if _boxes_meet(a, b) else a


# ---- pictures --------------------------------------------------------------------------------------------------------
# Drawn here, in software: the server runs without a display, and the kernel build has no renderer.

VIEWS = {  # name: (towards the viewer, right)
    "front": ((0, -1, 0), (1, 0, 0)),
    "back": ((0, 1, 0), (-1, 0, 0)),
    "right": ((1, 0, 0), (0, 1, 0)),
    "left": ((-1, 0, 0), (0, -1, 0)),
    "top": ((0, 0, 1), (1, 0, 0)),
    "bottom": ((0, 0, -1), (1, 0, 0)),
    "iso": ((1, -1, 1), (1, 1, 0)),
    "iso_back": ((-1, 1, 1), (-1, -1, 0)),
    "iso_below": ((1, -1, -1), (1, 1, 0)),
}
SECTION_RE = re.compile(r"^([xyz])=(-?\d+(?:\.\d+)?)$")
SECTION_VIEW = {"x": "right", "y": "front", "z": "top"}
MAX_VIEWS = 4
PART, CONTEXT, CUT, CONTEXT_CUT = (168, 184, 204), (236, 178, 96), (214, 84, 72), (176, 112, 20)
SHARPER = 2  # drawn this much larger, then scaled down


def parse_views(text):
    views = json.loads(text)
    if not isinstance(views, list) or not 1 <= len(views) <= MAX_VIEWS:
        raise BuildError(f"give 1 to {MAX_VIEWS} views")
    for view in views:
        if view not in VIEWS and not (isinstance(view, str) and SECTION_RE.match(view)):
            raise BuildError(f"unknown view {view!r}: use {', '.join(VIEWS)}, or a cut such as `x=10`, `y=0`, `z=2.5`")
    return views


def _cut(shape, axis, at):
    """The half of the shape behind the cut, as the section's view sees it."""
    from build123d import Box, Pos

    box = shape.bounding_box()
    lo, hi = np.array([*box.min]) - 1, np.array([*box.max]) + 1
    i = "xyz".index(axis)
    if axis == "y":
        lo[i] = max(lo[i], at)
    else:
        hi[i] = min(hi[i], at)
    if hi[i] - lo[i] <= 1e-6:
        return None
    half = shape & (Pos(*((lo + hi) / 2)) * Box(*(hi - lo)))
    return half if half is not None and _solids(half) else None


def _edges(shape, step):
    """The outline of every face as polylines, without the seams the kernel adds to round faces."""
    from build123d import GeomType
    from OCP.BRep import BRep_Tool

    lines, seen = [], set()
    for face in shape.faces():
        for edge in face.edges():
            key = hash(edge)
            if key in seen or BRep_Tool.Degenerated_s(edge.wrapped):
                continue
            seen.add(key)
            if BRep_Tool.IsClosed_s(edge.wrapped, face.wrapped):
                continue
            n = 2 if edge.geom_type == GeomType.LINE else int(min(96, max(8, edge.length / step)))
            lines.append(np.array([[*p] for p in edge.positions(np.linspace(0, 1, n))]))
    return lines


def _raster(points, depth, shape):
    """Which triangle is in front at each pixel. `points` is n x 3 x 2 in pixels, `depth` n x 3, larger is nearer."""
    h, w = shape
    nearest, owner = np.full(h * w, -np.inf), np.full(h * w, -1)
    lo = np.clip(np.floor(points.min(axis=1)), 0, [w, h]).astype(int)
    hi = np.clip(np.ceil(points.max(axis=1)) + 1, 0, [w, h]).astype(int)
    span = hi - lo
    count = span[:, 0] * span[:, 1]
    a, b, c = points[:, 0], points[:, 1], points[:, 2]
    area = (b[:, 0] - a[:, 0]) * (c[:, 1] - a[:, 1]) - (b[:, 1] - a[:, 1]) * (c[:, 0] - a[:, 0])
    todo = np.flatnonzero((count > 0) & (np.abs(area) > 1e-9))
    for chunk in np.split(todo, np.flatnonzero(np.diff(np.cumsum(count[todo]) // 4_000_000)) + 1):
        if not len(chunk):
            continue
        n = count[chunk]
        t = np.repeat(chunk, n)
        k = np.arange(n.sum()) - np.repeat(np.cumsum(n) - n, n)
        x, y = lo[t, 0] + k % span[t, 0], lo[t, 1] + k // span[t, 0]
        px, py = x + 0.5, y + 0.5
        wb = ((px - a[t, 0]) * (c[t, 1] - a[t, 1]) - (py - a[t, 1]) * (c[t, 0] - a[t, 0])) / area[t]
        wc = ((b[t, 0] - a[t, 0]) * (py - a[t, 1]) - (b[t, 1] - a[t, 1]) * (px - a[t, 0])) / area[t]
        hit = (wb >= -1e-9) & (wc >= -1e-9) & (wb + wc <= 1 + 1e-9)
        t, at, wb, wc = t[hit], (y * w + x)[hit], wb[hit], wc[hit]
        z = depth[t, 0] * (1 - wb - wc) + depth[t, 1] * wb + depth[t, 2] * wc
        np.maximum.at(nearest, at, z)
        front = z == nearest[at]
        owner[at[front]] = t[front]
    return nearest.reshape(h, w), owner.reshape(h, w)


def _ticks(lo, hi, want):
    rough = (hi - lo) / want
    step = next(m * 10.0**e for e in range(-3, 6) for m in (1, 2, 5) if m * 10.0**e >= rough)
    return [i * step for i in range(math.ceil(lo / step), math.floor(hi / step) + 1)]


def _tile(bodies, view, zoom, size, marks):
    """One view: `bodies` is [(shape, colour, colour where cut)]."""
    from PIL import Image, ImageDraw, ImageFont

    w, h = size
    section = SECTION_RE.match(view)
    toward, right = (np.array(v, float) for v in VIEWS[SECTION_VIEW[section[1]] if section else view])
    toward, right = toward / np.linalg.norm(toward), right / np.linalg.norm(right)
    up = np.cross(toward, right)
    square = np.abs(toward).max() > 0.999
    title = f"cut at {view}, seen from {SECTION_VIEW[section[1]]}" if section else view

    # Every view keeps the uncut size, so a cut lines up with the plain view.
    boxes = [s.bounding_box() for s, _, _ in bodies]
    lo, hi = np.min([[*b.min] for b in boxes], axis=0), np.max([[*b.max] for b in boxes], axis=0)
    ends = np.array([[(lo, hi)[i >> j & 1][j] for j in range(3)] for i in range(8)])
    across, high = ends @ right, ends @ up
    centre = np.array([across.min() + across.max(), high.min() + high.max()]) / 2
    extent = np.array([np.ptp(across), np.ptp(high)])
    if zoom:
        at = np.array(zoom["at"], float)
        centre, extent = np.array([at @ right, at @ up]), np.array([zoom["size"]] * 2, float)
    left, top, foot = (64, 34, 40) if square else (24, 34, 24)
    room = np.array([w - left - 24, h - top - foot])
    scale = float((room / np.maximum(extent * 1.04, 1e-6)).min())
    middle = np.array([left + room[0] / 2, top + room[1] / 2])

    def pixels(p, k=1):
        q = np.stack([p @ right, p @ up], axis=-1) - centre
        return (middle + q * [scale, -scale]) * k

    image = Image.new("RGB", (w, h), (255, 255, 255))
    corners, colours, lines = [], [], []
    for body, colour, cut_colour in bodies:
        if section:
            body = _cut(body, section[1], float(section[2]))
            if body is None:
                continue
            body = _compound(body)
        mesh, _ = triangles_of(body, max(0.002, 0.25 / scale), 0.15 if len(body.faces()) < 300 else 0.5)
        normal = np.cross(mesh[:, 1] - mesh[:, 0], mesh[:, 2] - mesh[:, 0])
        normal /= np.maximum(np.linalg.norm(normal, axis=1), 1e-12)[:, None]
        light = 0.42 + 0.58 * np.clip(normal @ (0.75 * toward + 0.35 * up - 0.45 * right), 0, 1)
        shade = np.outer(light, colour)
        if section:
            i = "xyz".index(section[1])
            shade[np.abs(mesh[:, :, i] - float(section[2])).max(axis=1) < 1e-4] = cut_colour
        corners.append(mesh)
        colours.append(shade)
        lines += _edges(body, 1.5 / scale)
    nearest = None
    if corners:
        corners, colours = np.concatenate(corners), np.concatenate(colours)
        big = (h * SHARPER, w * SHARPER)
        nearest, owner = _raster(pixels(corners, SHARPER), corners @ toward, big)
        canvas = np.full((*big, 3), 255.0)
        canvas[owner >= 0] = colours[owner[owner >= 0]]
        slack = 1.2 / scale
        for line in lines:
            p, z = pixels(line, SHARPER), line @ toward
            n = np.maximum(1, np.ceil(np.linalg.norm(np.diff(p, axis=0), axis=1))).astype(int)
            s = np.repeat(np.arange(len(n)), n)
            f = ((np.arange(n.sum()) - np.repeat(np.cumsum(n) - n, n)) / n[s])[:, None]
            xy = np.floor(p[s] * (1 - f) + p[s + 1] * f).astype(int)
            z = z[s] * (1 - f[:, 0]) + z[s + 1] * f[:, 0]
            for dx, dy in ((0, 0), (1, 0), (0, 1), (1, 1)):
                x, y = xy[:, 0] + dx, xy[:, 1] + dy
                ok = (x >= 0) & (x < big[1]) & (y >= 0) & (y < big[0])
                seen = z[ok] >= nearest[y[ok], x[ok]] - slack
                canvas[y[ok][seen], x[ok][seen]] = (28, 32, 40)
        image = Image.fromarray(canvas.astype(np.uint8)).resize((w, h), Image.Resampling.LANCZOS)

    draw, font, small = ImageDraw.Draw(image), ImageFont.load_default(18), ImageFont.load_default(14)
    for shown in marks:
        for t, opens, sign in ((shown.lo, shown.opens_lo, -1), (shown.hi, shown.opens_hi, 1)):
            if section or not opens or (sign * shown.axis) @ toward < 0.3 or nearest is None:
                continue
            end = shown.at(t)
            x, y = pixels(end)
            col, row = int(x * SHARPER), int(y * SHARPER)
            if 0 <= row < nearest.shape[0] and 0 <= col < nearest.shape[1] and nearest[row, col] <= end @ toward + 0.05:
                draw.text((x, y), shown.id, (190, 20, 30), small, "mm", stroke_width=3, stroke_fill="white")
                break
    draw.rectangle((0, 0, w, top - 6), fill="white")
    draw.text((12, 6), title, (20, 20, 20), font)
    if square:
        names = ["XYZ"[int(np.argmax(np.abs(v)))] for v in (right, up)]
        signs = [np.sign(v[np.argmax(np.abs(v))]) for v in (right, up)]
        draw.rectangle((0, h - foot + 6, w, h), fill="white")
        draw.rectangle((0, top - 6, left - 8, h), fill="white")
        half = room / scale / 2
        for value in _ticks(centre[0] - half[0], centre[0] + half[0], 9):
            x = middle[0] + (value - centre[0]) * scale
            draw.line((x, h - foot + 6, x, h - foot + 12), (90, 90, 90))
            draw.text((x, h - foot + 14), _num(value * signs[0]), (60, 60, 60), small, "ma")
        for value in _ticks(centre[1] - half[1], centre[1] + half[1], 8):
            y = middle[1] - (value - centre[1]) * scale
            draw.line((left - 14, y, left - 8, y), (90, 90, 90))
            draw.text((left - 17, y), _num(value * signs[1]), (60, 60, 60), small, "rm")
        label = f"mm; {names[0]} across, {names[1]} up"
        draw.text((w - 12, 9), label, (60, 60, 60), small, "ra")
    else:
        for i, name in enumerate("XYZ"):
            v = np.eye(3)[i]
            tip = np.array([46, h - 46]) + 32 * np.array([v @ right, -(v @ up)])
            draw.line((46, h - 46, *tip), (60, 60, 60), 2)
            draw.text(tuple(tip + 9 * np.array([v @ right, -(v @ up)])), name, (20, 20, 20), small, "mm")
        length = _ticks(0, extent.max(), 5)[1]
        draw.line((w - 24 - length * scale, h - 22, w - 24, h - 22), (20, 20, 20), 3)
        draw.text((w - 24, h - 28), f"{_num(length)} mm", (20, 20, 20), small, "rs")
    draw.rectangle((0, 0, w - 1, h - 1), outline=(190, 190, 190))
    return image


def _compound(shape):
    from build123d import Compound

    return Compound(children=list(_solids(shape))) if isinstance(shape, list) else shape


def picture(part, views, others=(), zoom=None):
    """The views side by side in one PNG, as the `image` the server passes on."""
    from PIL import Image

    bodies = [(part, PART, CUT), *((o, CONTEXT, CONTEXT_CUT) for o in others)]
    try:
        marks = features(part)[0]
        marks = [] if len(marks) > 60 else marks
    except Exception:  # labels are a help; a picture without them is still one
        marks = []
    columns = 1 if len(views) == 1 else 2
    size = (1000, 800) if columns == 1 else (740, 600)
    sheet = Image.new("RGB", (size[0] * columns, size[1] * math.ceil(len(views) / columns)), "white")
    for i, view in enumerate(views):
        sheet.paste(_tile(bodies, view, zoom, size, marks), (i % columns * size[0], i // columns * size[1]))
    data = io.BytesIO()
    sheet.quantize(128, dither=Image.Dither.NONE).save(data, "PNG", optimize=True)
    return {"mime_type": "image/png", "data": base64.b64encode(data.getvalue()).decode()}


# ---- assemblies ------------------------------------------------------------------------------------------------------
# A design of several parts is what build123d already calls an assembly: a Compound whose children have a label, maybe a
# color, and a place. The source can also hold these lists, so they use the same dimensions as the geometry:
#   moves  how it works:       {"name": "Open the lid", "parts": [{"part": "lid", "turn": 110, "at": ..., "axis": ...}]}
#   steps  how it is put together: {"add": "lid", "from": (0, 0, 40), "text": "Drop the lid on the pins"}
#   buy    what is not printed: {"name": "M3 x 10 screw", "count": 4}; a part with that label is not printed either
#   tools  what it takes:      "2 mm hex key"
# and `print_as`, for parts that do not lie on the bed as they were drawn: {"hinge pin": Rot(0, 90, 0)}. A part's own
# coordinates are those before any Pos or Rot, so a part that was only turned with Rot counts as drawn unturned.

MAX_MOVES, MAX_STEPS, MAX_BUY, MAX_TOOLS, MAX_INSTANCES = 8, 40, 30, 12, 300
MAX_NAME_CHARS, MAX_STEP_CHARS = 40, 160
PARTS_DIR = "parts"


class Instance:
    """One part where it stands. `kind` is the index of its shape: equal parts share one."""

    def __init__(self, shape, place):
        self.shape, self.place, self.kind = shape, place, None

    @property
    def name(self):
        return self.shape.label.strip()


class Kind:
    """One shape in the part's own coordinates, and how often it is used."""

    def __init__(self, name, shape, colour):
        self.name, self.shape, self.colour, self.count = name, shape, colour, 0


def _leaves(shape, place):
    from build123d import Compound

    place = place * shape.location
    children = shape.children if isinstance(shape, Compound) else ()
    return [leaf for child in children for leaf in _leaves(child, place)] if children else [Instance(shape, place)]


def _unplaced(shape):
    """The shape in its own coordinates: as the agent drew it, before it was moved to its place."""
    from build123d import Compound
    from OCP.TopAbs import TopAbs_COMPOUND
    from OCP.TopLoc import TopLoc_Location

    drawn = shape.wrapped.Located(TopLoc_Location())
    return Compound(drawn) if drawn.ShapeType() == TopAbs_COMPOUND else type(shape).cast(drawn)


def _colour(shape):
    if shape.color is None:
        return None
    return "#" + "".join(f"{round(max(0.0, min(1.0, c)) * 255):02x}" for c in tuple(shape.color)[:3])


class Assembly:
    """The parts of a design. A design of one part is an assembly of one."""

    def __init__(self, shape, name):
        from build123d import Location

        found = _leaves(shape, Location())
        self.several = len(found) > 1 and all(i.name for i in found)
        if not self.several:
            # One part, or bodies without names: drawn as one, where it stands.
            colour = _colour(found[0].shape) if len(found) == 1 else _colour(shape)
            self.kinds, self.instances = [Kind(name, shape, colour)], [Instance(shape, Location())]
            self.instances[0].kind, self.kinds[0].count = 0, 1
            return
        if len(found) > MAX_INSTANCES:
            raise BuildError(f"{len(found)} parts: a design may have {MAX_INSTANCES}")
        self.kinds, self.instances = [], found
        for one in found:
            for i, kind in enumerate(self.kinds):
                if kind.name == one.name and kind.shape.wrapped.IsPartner(one.shape.wrapped):
                    one.kind = i
                    break
            else:
                one.kind = len(self.kinds)
                self.kinds.append(Kind(one.name, _unplaced(one.shape), _colour(one.shape)))
            self.kinds[one.kind].count += 1
        for name, kinds in self.by_name().items():
            if len(name) > MAX_NAME_CHARS:
                raise BuildError(f"the label {name!r} is over {MAX_NAME_CHARS} characters")
            volumes = [k.shape.volume for k in kinds]
            if max(volumes) - min(volumes) > 1e-3 * max(volumes):
                raise BuildError(
                    f"two different parts are both labelled {name!r}: give each its own label, or place copies of one "
                    f"shape (`Pos(x, y, z) * part`)"
                )

    def by_name(self):
        """The kinds under each label. Copies that were built again, not placed, are kinds of their own."""
        names = {}
        for kind in self.kinds:
            names.setdefault(kind.name, []).append(kind)
        return names

    def select(self, wanted, where):
        """The instances an entry means: a label (every part with it), a part or group from the source, or a list."""
        if isinstance(wanted, (list, tuple)):
            return sorted({i for one in wanted for i in self.select(one, where)})
        if isinstance(wanted, str):
            found = [i for i, one in enumerate(self.instances) if self.kinds[one.kind].name == wanted.strip()]
        else:
            leaves = getattr(wanted, "leaves", None) or [wanted]
            found = [i for i, one in enumerate(self.instances) if any(one.shape is leaf for leaf in leaves)]
        if not found:
            what = repr(wanted) if isinstance(wanted, str) else f"that {type(wanted).__name__}"
            raise BuildError(
                f"{where}: {what} is not a part of `result`. Use a label ({', '.join(list(self.by_name())[:12])}) or "
                f"the object that is a child of `result`"
            )
        return found


def _entries(namespace, name, limit, text=False):
    """A list the source may define for its assembly. Another variable of that name (`steps = 12`) is not one."""
    value = namespace.get(name)
    if not isinstance(value, (list, tuple)) or not value:
        return []
    kinds = (dict, str) if text else (dict,)
    if not any(isinstance(one, kinds) for one in value):
        return []
    for i, one in enumerate(value, 1):
        if not isinstance(one, kinds):
            raise BuildError(f"`{name}` entry {i} is {type(one).__name__}: every entry must be a dict")
    if len(value) > limit:
        raise BuildError(f"`{name}` has {len(value)} entries: at most {limit}")
    return value


def _fields(entry, where, allowed):
    if unknown := sorted(set(entry) - set(allowed)):
        raise BuildError(f"{where}: unknown {', '.join(map(repr, unknown))}; it takes {', '.join(allowed)}")


def _line(value, where, limit):
    text = " ".join(str(value or "").split())
    if not text or len(text) > limit:
        raise BuildError(f"{where}: needs one line of 1 to {limit} characters, not {len(text)}")
    return text


def _triple(value, where):
    try:
        out = [float(c) for c in value]
    except (TypeError, ValueError):
        out = []
    if len(out) != 3 or not all(map(math.isfinite, out)):
        raise BuildError(f"{where}: needs three numbers (x, y, z), not {value!r}")
    return out


def _pose(place):
    """A Location as x, y, z and the quaternion w, x, y, z."""
    move = place.wrapped.Transformation()
    q, t = move.GetRotation(), move.TranslationPart()
    return [round(c, 6) + 0.0 for c in (t.X(), t.Y(), t.Z(), q.W(), q.X(), q.Y(), q.Z())]


def _matrix(pose):
    x, y, z, w, i, j, k = pose
    out = np.eye(4)
    out[:3, :3] = [
        [1 - 2 * (j * j + k * k), 2 * (i * j - k * w), 2 * (i * k + j * w)],
        [2 * (i * j + k * w), 1 - 2 * (i * i + k * k), 2 * (j * k - i * w)],
        [2 * (i * k - j * w), 2 * (j * k + i * w), 1 - 2 * (i * i + j * j)],
    ]
    out[:3, 3] = x, y, z
    return out


def _motion(entry, assembly, where):
    from build123d import Location

    _fields(entry, where, ("part", "turn", "at", "axis", "slide", "frames", "during"))
    if "part" not in entry:
        raise BuildError(f"{where}: needs `part`")
    out = {"instances": assembly.select(entry["part"], where)}
    during = entry.get("during", (0, 1))
    try:
        start, end = (float(x) for x in during)
    except (TypeError, ValueError):
        start, end = 1.0, 0.0
    if not 0 <= start < end <= 1:
        raise BuildError(f"{where}: `during` is the share of the move it takes, such as (0, 0.5), not {during!r}")
    out["during"] = [start, end]
    if "frames" in entry:
        frames = entry["frames"]
        if {"turn", "slide", "at", "axis"} & set(entry):
            raise BuildError(f"{where}: `frames` already says where the part goes; leave out turn, slide, at and axis")
        if len(out["instances"]) != 1:
            raise BuildError(f"{where}: `frames` places one part; this names {len(out['instances'])}")
        if not isinstance(frames, (list, tuple)) or not 2 <= len(frames) <= 200:
            raise BuildError(f"{where}: `frames` needs 2 to 200 build123d Locations")
        if not all(isinstance(f, Location) for f in frames):
            raise BuildError(f"{where}: every one of `frames` must be a build123d Location")
        rest = assembly.instances[out["instances"][0]].place.inverse()
        out["frames"] = [_pose(f * rest) for f in frames]
        return out
    if not {"turn", "slide"} & set(entry):
        raise BuildError(f"{where}: needs `turn` (degrees, with `at` and `axis`), `slide` (x, y, z) or `frames`")
    if "turn" in entry:
        axis = _triple(entry.get("axis"), f"{where} `axis`")
        length = math.sqrt(sum(c * c for c in axis))
        if length < 1e-9:
            raise BuildError(f"{where}: `axis` must not be zero")
        try:
            out["turn"] = float(entry["turn"])
        except (TypeError, ValueError):
            raise BuildError(f"{where}: `turn` is a number of degrees, not {entry['turn']!r}") from None
        out["at"], out["axis"] = _triple(entry.get("at"), f"{where} `at`"), [c / length for c in axis]
    if "slide" in entry:
        out["slide"] = _triple(entry["slide"], f"{where} `slide`")
    return out


def _motion_at(motion, t):
    """Where a motion has brought its parts at `t` (0 to 1) of the move, as a matrix in the design's coordinates."""
    start, end = motion["during"]
    t = min(1.0, max(0.0, (t - start) / (end - start)))
    if "frames" in motion:
        frames = motion["frames"]
        i = min(int(t * (len(frames) - 1)), len(frames) - 2)
        f = t * (len(frames) - 1) - i
        a, b = np.array(frames[i]), np.array(frames[i + 1])
        if a[3:] @ b[3:] < 0:
            b[3:] = -b[3:]
        mixed = a + (b - a) * f
        mixed[3:] /= np.linalg.norm(mixed[3:])
        return _matrix(mixed)
    out = np.eye(4)
    if "turn" in motion:
        half = math.radians(motion["turn"] * t) / 2
        out = _matrix([0, 0, 0, math.cos(half), *(math.sin(half) * np.array(motion["axis"]))])
        at = np.array(motion["at"])
        out[:3, 3] = at - out[:3, :3] @ at
    if "slide" in motion:
        out[:3, 3] += t * np.array(motion["slide"])
    return out


def moved(move, instance, t):
    """The matrix that takes an instance from its place to where the move has it at `t`. Entries for the same part
    apply in the order they are listed, each in the coordinates of the design at rest: elbow first, then shoulder."""
    out = np.eye(4)
    for motion in move["parts"]:
        if instance in motion["instances"]:
            out = _motion_at(motion, t) @ out
    return out


def read_plans(namespace, assembly):
    """The moves, steps, things to buy and tools in the source, checked against the parts."""
    moves = []
    for i, entry in enumerate(_entries(namespace, "moves", MAX_MOVES), 1):
        where = f"`moves` entry {i}"
        _fields(entry, where, ("name", "parts"))
        parts = entry.get("parts")
        if not isinstance(parts, (list, tuple)) or not parts or not all(isinstance(m, dict) for m in parts):
            raise BuildError(f"{where}: `parts` is a list of dicts, one per moving part")
        name = _line(entry.get("name"), f"{where} `name`", MAX_NAME_CHARS)
        moves.append({"name": name, "parts": [_motion(m, assembly, f"{where} ({name})") for m in parts]})

    steps, placed = [], {}
    for i, entry in enumerate(_entries(namespace, "steps", MAX_STEPS), 1):
        where = f"`steps` entry {i}"
        _fields(entry, where, ("add", "from", "text"))
        step = {"text": _line(entry.get("text"), f"{where} `text`", MAX_STEP_CHARS), "instances": []}
        if "add" in entry:
            step["instances"] = assembly.select(entry["add"], where)
            for one in step["instances"]:
                if one in placed:
                    name = assembly.kinds[assembly.instances[one].kind].name
                    raise BuildError(f"{where}: {name!r} was already added in step {placed[one]}")
                placed[one] = i
        if "from" in entry:
            step["from"] = _triple(entry["from"], f"{where} `from`")
        steps.append(step)

    names, buy = assembly.by_name(), []
    for i, entry in enumerate(_entries(namespace, "buy", MAX_BUY, text=True), 1):
        where = f"`buy` entry {i}"
        entry = {"name": entry} if isinstance(entry, str) else entry
        _fields(entry, where, ("name", "count", "note"))
        name = _line(entry.get("name"), f"{where} `name`", 2 * MAX_NAME_CHARS)
        used = sum(k.count for k in names.get(name, ())) if assembly.several else 0
        count = entry.get("count", used or 1)
        if not isinstance(count, int) or count < max(1, used):
            raise BuildError(f"{where}: `count` is {count!r}, and the design uses {used or 'at least one'}")
        item = {"name": name, "count": count}
        if entry.get("note"):
            item["note"] = _line(entry["note"], f"{where} `note`", 2 * MAX_NAME_CHARS)
        buy.append(item)
    tools = [_line(t, "`tools`", 2 * MAX_NAME_CHARS) for t in _entries(namespace, "tools", MAX_TOOLS, text=True)]

    plans, warnings = {"moves": moves, "steps": steps, "buy": buy, "tools": tools}, []
    left = Counter(assembly.kinds[one.kind].name for i, one in enumerate(assembly.instances) if i not in placed)
    if steps and left:
        warnings.append("in no step: " + ", ".join(f"{n} x {name}" for name, n in left.items()))
    return plans, warnings


def named_sizes(source: Path, limit=30):
    """The dimensions at the top of the source, `WALL = 2.4  # outer wall`: name, value, the comment as a note."""
    text = source.read_text(encoding="utf-8")
    lines, out = text.splitlines(), []
    for node in ast.parse(text).body:
        if not isinstance(node, ast.Assign) or len(node.targets) != 1 or not isinstance(node.targets[0], ast.Name):
            continue
        try:
            value = ast.literal_eval(node.value)
        except ValueError:
            continue
        name = node.targets[0].id
        if isinstance(value, bool) or not isinstance(value, (int, float)) or name.startswith("_"):
            continue
        size = {"name": name, "value": value}
        rest = lines[node.end_lineno - 1].encode()[node.end_col_offset :].decode(errors="ignore").strip()
        if rest.startswith("#"):
            size["note"] = rest.lstrip("# ").strip()[:80]
        out.append(size)
    return out[:limit]


# ---- do the parts get in each other's way? ---------------------------------------------------------------------------

CLASH_MM3 = 0.5
# Unevenly spread, so that a turning gear is not caught with its teeth in the same place each time.
CLASH_AT = [round((k - 0.5 + 0.618 * k % 1) / 8, 3) for k in range(1, 8)] + [1.0]
CLASH_BUDGET_S, CLASH_TIMEOUT_S = 25, 40


def _placed(shape, matrix):
    """The shape moved by a rigid 4 x 4 matrix."""
    from build123d import Location
    from OCP.gp import gp_Trsf

    move = gp_Trsf()
    move.SetValues(*matrix[:3].flatten().tolist())
    return shape.moved(Location(move))


def _corners(shape):
    box = shape.bounding_box()
    ends = np.array([[*box.min], [*box.max]])
    return np.array([[*ends[[i >> k & 1 for k in range(3)], range(3)], 1.0] for i in range(8)])


def clashes(kinds, instances, moves, budget=CLASH_BUDGET_S):
    """Where two parts share space, at rest and over each move: {"at_rest": [...], "moves": [...], "unchecked": n}.

    `instances` is [(kind, matrix)]. A move is looked at in the places of CLASH_AT, so a brief clash between two of them
    can be missed. Overlap a pair already has at rest (a press fit) does not count again in a move."""
    deadline = time.monotonic() + budget
    corners, out, rest = [_corners(k) for k in kinds], {"at_rest": [], "moves": []}, {}
    unchecked = 0

    def overlap(a, b, at):
        """Shared volume of instances a and b, and its middle; None when there was no time for it."""
        nonlocal unchecked
        boxes = [(at[i] @ corners[instances[i][0]].T).T[:, :3] for i in (a, b)]
        if (np.minimum(*(x.max(axis=0) for x in boxes)) - np.maximum(*(x.min(axis=0) for x in boxes))).min() <= 1e-4:
            return 0.0, None
        if time.monotonic() > deadline:
            unchecked += 1
            return None
        # In a's own coordinates, so only one of the two moves.
        between = np.linalg.inv(at[a]) @ at[b]
        volume, pieces = _pieces(kinds[instances[a][0]] & _placed(kinds[instances[b][0]], between), limit=1)
        if not pieces or "min" not in pieces[0]:
            return 0.0, None
        middle = (np.array(pieces[0]["min"]) + pieces[0]["max"]) / 2
        return volume, (at[a] @ [*middle, 1.0])[:3]

    places = [m for _, m in instances]
    pairs = [(a, b) for a in range(len(instances)) for b in range(a + 1, len(instances))]
    for a, b in pairs:
        if (found := overlap(a, b, places)) is None:
            continue
        rest[a, b] = found[0]
        if found[0] > CLASH_MM3:
            out["at_rest"].append({"parts": [a, b], "mm3": round(found[0], 1), "at": _point(found[1])})
    for number, move in enumerate(moves):
        moving = {i for motion in move["parts"] for i in motion["instances"]}
        worst = {}
        for t in CLASH_AT:
            shift = [moved(move, i, t) for i in range(len(instances))]
            at = [m @ place for m, place in zip(shift, places)]
            for a, b in pairs:
                if not {a, b} & moving or np.allclose(shift[a], shift[b], atol=1e-6):
                    continue
                if (found := overlap(a, b, at)) is None or found[0] - rest.get((a, b), 0) <= CLASH_MM3:
                    continue
                one = worst.setdefault((a, b), {"move": number, "parts": [a, b], "mm3": 0.0, "from": round(float(t), 3)})
                if found[0] > one["mm3"]:
                    one.update(mm3=round(found[0], 1), at=_point(found[1]))
        out["moves"] += worst.values()
    if unchecked:
        out["unchecked"] = unchecked
    return out


def _start_clashes(assembly, moves, folder: Path):
    """Look for clashes in a process of its own, as with the comparison: a boolean can hang inside the kernel."""
    from build123d import export_brep

    for i, kind in enumerate(assembly.kinds):
        export_brep(kind.shape, str(folder / f"{i}.brep"))
    job = {
        "kinds": len(assembly.kinds),
        "instances": [[one.kind, _matrix(_pose(one.place)).tolist()] for one in assembly.instances],
        "moves": moves,
    }
    (folder / "job.json").write_text(json.dumps(job))
    command = [sys.executable, os.path.abspath(__file__), "clashes", "--folder", str(folder)]
    return subprocess.Popen(command, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)


def run_clashes(args) -> dict:
    from build123d import import_brep

    job = json.loads((args.folder / "job.json").read_text())
    kinds = [import_brep(str(args.folder / f"{i}.brep")) for i in range(job["kinds"])]
    instances = [(kind, np.array(matrix)) for kind, matrix in job["instances"]]
    return {"ok": True, **clashes(kinds, instances, job["moves"])}


def clash_lines(found, assembly, moves):
    """One line per clash, for the agent and the card."""

    def names(one):
        a, b = (assembly.kinds[assembly.instances[i].kind].name for i in one["parts"])
        return f"{a} and {b}"

    lines = [f"{names(c)} overlap: {_num(c['mm3'], 1)} mm3 at {_at(c['at'])}" for c in found.get("at_rest", ())]
    for c in found.get("moves", ()):
        lines.append(
            f"{moves[c['move']]['name']}: {names(c)} collide from {round(100 * c['from'])}% of the move, up to "
            f"{_num(c['mm3'], 1)} mm3 at {_at(c['at'])}"
        )
    return lines[:12] + ([f"and {len(lines) - 12} more"] if len(lines) > 12 else [])


# ---- the design card -------------------------------------------------------------------------------------------------

MAX_DESIGN_TRIANGLES = 600_000


def _drawn(shape, tolerance):
    """A part's mesh for the card: vertices and triangles face by face, so a clicked triangle names its face, and the
    outline of the faces as separate line segments."""
    from OCP.BRep import BRep_Tool
    from OCP.BRepMesh import BRepMesh_IncrementalMesh
    from OCP.BRepTools import BRepTools
    from OCP.TopLoc import TopLoc_Location

    faces = shape.faces()
    BRepTools.Clean_s(shape.wrapped)  # the STL's mesh is far finer than a screen needs
    BRepMesh_IncrementalMesh(shape.wrapped, tolerance, False, 0.25, True)
    points, triangles, starts, names, n = [], [], [], [], 0
    for face in faces:
        where = TopLoc_Location()
        mesh = BRep_Tool.Triangulation_s(face.wrapped, where)
        if mesh is None:
            continue
        move = where.Transformation()
        nodes = np.array([_xyz(mesh.Node(i).Transformed(move)) for i in range(1, mesh.NbNodes() + 1)])
        index = np.array([mesh.Triangle(i).Get() for i in range(1, mesh.NbTriangles() + 1)]) - 1
        if _reversed(face):
            index = index[:, ::-1]
        starts.append(sum(map(len, triangles)))
        points.append(nodes)
        triangles.append(index + n)
        names.append(_face_name(face) if len(faces) <= 1500 else "")
        n += len(nodes)
    segments = []
    if len(faces) <= 4000:
        for line in _edges(shape, max(0.2, 12 * tolerance)):
            segments.append(np.stack([line[:-1], line[1:]], axis=1).reshape(-1, 3))
    return {
        "positions": np.round(np.concatenate(points), 3).flatten().tolist(),
        "triangles": np.concatenate(triangles).flatten().tolist(),
        "faces": starts,
        "face_names": names,
        "edges": np.round(np.concatenate(segments), 3).flatten().tolist() if segments else [],
    }


def design(assembly, plans, sizes, report) -> dict:
    """Everything the design card draws, as the JSON the server cuts into pages."""
    bought = {b["name"] for b in plans["buy"]}
    kinds = []
    for kind in assembly.kinds:
        box = kind.shape.bounding_box()
        tolerance = max(0.02, box.diagonal / 1500)
        drawn = _drawn(kind.shape, tolerance)
        if len(drawn["triangles"]) // 3 > MAX_DESIGN_TRIANGLES // len(assembly.kinds):
            drawn = _drawn(kind.shape, 5 * tolerance)
        kinds.append(
            {
                "name": kind.name,
                "count": kind.count,
                "colour": kind.colour,
                "size": _point(box.size),
                "bought": assembly.several and kind.name in bought,
                **drawn,
            }
        )
    return {
        "format": "physical-design",
        "version": 1,
        "name": report["name"],
        "size": report["bbox"]["size"],
        "kinds": kinds,
        "instances": [{"kind": one.kind, "place": _pose(one.place)} for one in assembly.instances],
        "sizes": sizes,
        "warnings": report["warnings"],
        **plans,
    }


# ---- commands --------------------------------------------------------------------------------------------------------


def _describe(shape, report):
    """Add what the numbers above cannot show: the holes and cylinders there are, and walls too thin to print."""
    found, corners = features(shape)
    report["holes"] = feature_lines(found, "H")
    report["cylinders"] = feature_lines(found, "C")
    if corners:
        report["rounded_corners"] = corners
    if thin := [w for w in thin_walls(shape, limit=1.0) if too_thin(w)]:
        places = "; ".join(f"{_num(thickness)} mm at {_at(middle)}" for thickness, middle, _ in thin[:4])
        more = f"; and {len(thin) - 4} more" if len(thin) > 4 else ""
        report["warnings"].append(f"walls a {LINE_MM:g} mm nozzle may not print: {places}{more}")


def _start_compare(old: Path, new: Path):
    """Compare in a process of its own: a boolean between two near-identical solids can hang inside the kernel, where
    no timeout reaches it."""
    command = [sys.executable, os.path.abspath(__file__), "compare", "--old", str(old), "--new", str(new)]
    return subprocess.Popen(command, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)


def _finish(process, timeout):
    """The answer of a child process of this worker, or why there is none."""
    try:
        out, _ = process.communicate(timeout=timeout)
        answer = json.loads(out.splitlines()[-1])
        return answer if answer.pop("ok") else answer["error"]
    except subprocess.TimeoutExpired:
        process.kill()
        process.communicate()
        return f"it took over {timeout} s"
    except (ValueError, IndexError):
        return "it crashed"


def _finish_compare(process):
    answer = _finish(process, COMPARE_TIMEOUT_S)
    return {"note": f"not compared with the last build: {answer}"} if isinstance(answer, str) else answer


def _part_file(name):
    """The file name of a part: its label in lowercase words joined by hyphens."""
    return re.sub(r"[^a-z0-9]+", "-", name.lower()).strip("-")


def read_print_as(namespace, assembly):
    from build123d import Location

    turned = namespace.get("print_as")
    if not isinstance(turned, dict):
        return {}
    for name, how in turned.items():
        if name not in assembly.by_name():
            raise BuildError(f"`print_as`: {name!r} is not a label in `result` ({', '.join(list(assembly.by_name())[:12])})")
        if not isinstance(how, Location):
            raise BuildError(f"`print_as` of {name!r} must be a Rot or Location, not {type(how).__name__}")
    return turned


def _export_parts(assembly, bought, print_as, folder: Path):
    """An STL and the numbers for each different part, as it lies on the bed."""
    from build123d import export_stl

    report, files = [], {}
    for name, kinds in assembly.by_name().items():
        shape = kinds[0].shape
        if name in print_as:
            shape = shape.moved(print_as[name])
        size = shape.bounding_box().size
        part = {"name": name, "count": sum(k.count for k in kinds), "size": _point(size, 3)}
        report.append(part)
        if name in bought:
            part["bought"] = True
            continue
        file = _part_file(name)
        if not file or file in files:
            raise BuildError(f"the labels {name!r} and {files.get(file, '')!r} make the same file name; rename one")
        files[file] = name
        stl = folder / f"{file}.stl"
        export_stl(shape, str(stl), tolerance=STL_TOLERANCE_MM, angular_tolerance=STL_ANGULAR_TOLERANCE_RAD)
        numbers = measure(shape, stl, file, stl)
        for key in ("volume_mm3", "solid_mass_pla_g"):
            part[key] = round(numbers[key], 2)
        part["warnings"] = numbers["warnings"]
        if size.Z > 8 * min(size.X, size.Y):
            part["warnings"].append(
                f"it would print standing up, {_num(size.Z, 1)} mm tall on {_num(size.X, 1)} x {_num(size.Y, 1)} mm; "
                f"lay it down with `print_as = {{{name!r}: Rot(0, 90, 0)}}`"
            )
        try:
            _describe(shape, part)
        except Exception as exc:  # as for a single part
            part["note"] = f"holes and walls could not be read ({type(exc).__name__}: {exc})"
        for key in ("warnings", "holes", "cylinders"):
            if not part.get(key):
                part.pop(key, None)
        part["stl"] = stl.name
    return report


PLATE_GAP_MM = 6.0


def lay_out(sizes, bed=BED_MM - 2 * PLATE_GAP_MM, gap=PLATE_GAP_MM):
    """Where to put boxes of these (x, y) sizes on one bed, in rows, the deepest first: the corner of each, or None
    when they do not fit."""
    corners, x, y, row = [None] * len(sizes), 0.0, 0.0, 0.0
    for i in sorted(range(len(sizes)), key=lambda i: (-sizes[i][1], -sizes[i][0])):
        across, deep = sizes[i]
        if x and x + across > bed:
            x, y, row = 0.0, y + row + gap, 0.0
        if x + across > bed or y + deep > bed:
            return None
        corners[i] = (x, y)
        x, row = x + across + gap, max(row, deep)
    return corners


def _export_plate(parts, folder: Path, stl: Path):
    """All the printed parts side by side in one STL, so that they are one print. Returns its entry in the report."""
    record = np.dtype([("normal", "<f4", 3), ("corners", "<f4", (3, 3)), ("extra", "<u2")])
    pieces = [p for p in parts if "stl" in p for _ in range(p["count"])]
    if len(pieces) < 2:
        return None
    corners = lay_out([p["size"][:2] for p in pieces])
    if corners is None:
        return {"note": f"{len(pieces)} printed pieces do not fit on one {BED_MM:g} mm bed: print them in groups"}
    meshes = []
    for piece, corner in zip(pieces, corners):
        mesh = np.frombuffer((folder / piece["stl"]).read_bytes(), record, offset=84).copy()
        low = mesh["corners"].min(axis=(0, 1))
        mesh["corners"] += np.array([*corner, 0.0], "f4") - low
        meshes.append(mesh)
    mesh = np.concatenate(meshes)
    stl.write_bytes(bytes(80) + struct.pack("<I", len(mesh)) + mesh.tobytes())
    return {"stl": stl.name, "pieces": len(pieces), "size": _point(np.ptp(mesh["corners"].reshape(-1, 3), axis=0))}


def _measure_assembly(shape, assembly, parts, name, step_path):
    box = shape.bounding_box()
    printed = [p for p in parts if not p.get("bought")]
    return {
        "ok": True,
        "name": name,
        "step": str(step_path),
        "bbox": {"min": _point(box.min, 4), "max": _point(box.max, 4), "size": _point(box.size, 4)},
        "volume_mm3": round(sum(p["volume_mm3"] * p["count"] for p in printed), 2),
        "solid_mass_pla_g": round(sum(p["solid_mass_pla_g"] * p["count"] for p in printed), 2),
        "warnings": [f"{p['name']}: {w}" for p in printed for w in p.pop("warnings", ())],
    }


def build(source: Path, out_dir: Path, name: str, printed, views=None, design_path=None) -> dict:
    from build123d import export_step, export_stl

    shape, namespace = run_source(source, printed)
    if not shape.solids():
        raise BuildError("the result is empty: it contains no solids")
    assembly = Assembly(shape, name)
    plans, plan_warnings = read_plans(namespace, assembly)
    print_as = read_print_as(namespace, assembly)

    out_dir.mkdir(parents=True, exist_ok=True)
    step_path = out_dir / f"{name}.step"
    stl_path = out_dir / f"{name}.stl"
    plate_path = out_dir / f"{name}-plate.stl"
    # Written aside and moved in at the end, so a failed export leaves the last good files alone.
    with tempfile.TemporaryDirectory(dir=out_dir, prefix=".cad-build-") as staging:
        staging = Path(staging)
        new_step, new_stl = staging / step_path.name, staging / stl_path.name
        export_step(shape, str(new_step))
        comparing = _start_compare(step_path, new_step) if step_path.is_file() else None
        clashing = None
        try:
            if assembly.several:
                (staging / PARTS_DIR).mkdir()
                (staging / "clashes").mkdir()
                clashing = _start_clashes(assembly, plans["moves"], staging / "clashes")
                parts = _export_parts(assembly, {b["name"] for b in plans["buy"]}, print_as, staging / PARTS_DIR)
                report = _measure_assembly(shape, assembly, parts, name, step_path)
                report["parts"] = parts
                if plate := _export_plate(parts, staging / PARTS_DIR, staging / plate_path.name):
                    report["plate"] = plate
                found = _finish(clashing, CLASH_TIMEOUT_S)
                if isinstance(found, str):
                    report["clashes"] = [f"not checked: {found}"]
                else:
                    report["clashes"] = clash_lines(found, assembly, plans["moves"])
                    if found.get("unchecked"):
                        report["clashes"].append(f"{found['unchecked']} checks left out for time: make parts simpler")
            else:
                export_stl(
                    shape,
                    str(new_stl),
                    tolerance=STL_TOLERANCE_MM,
                    angular_tolerance=STL_ANGULAR_TOLERANCE_RAD,
                )
                report = measure(shape, new_stl, name, step_path)
                report["stl"] = str(stl_path)
                if len(getattr(shape, "children", ())) > 1:
                    report["warnings"].append("to make this a design of several parts, give every child a `label`")
                try:
                    _describe(shape, report)
                except Exception as exc:  # extra detail must not fail a build that worked
                    report["note"] = f"holes and walls could not be read ({type(exc).__name__}: {exc})"
            report["warnings"] += plan_warnings
            for key in ("moves", "steps"):
                if plans[key]:
                    report[key] = [m["name"] for m in plans[key]] if key == "moves" else len(plans[key])
            if comparing:
                report["change"] = _finish_compare(comparing)
        finally:
            for process in (comparing, clashing):
                if process and process.poll() is None:
                    process.kill()
                    process.communicate()
        new_step.replace(step_path)
        if assembly.several:
            folder = out_dir / PARTS_DIR
            folder.mkdir(exist_ok=True)
            for part in report["parts"]:
                if file := part.get("stl"):
                    (staging / PARTS_DIR / file).replace(folder / file)
                    part["stl"] = str(folder / file)
            made = {folder / f for f in (Path(p["stl"]).name for p in report["parts"] if "stl" in p)}
            if "stl" in report.get("plate", {}):
                (staging / plate_path.name).replace(plate_path)
                report["plate"]["stl"] = str(plate_path)
                made.add(plate_path)
        else:
            folder = None
            new_stl.replace(stl_path)
            made = {stl_path}
        there = [stl_path, plate_path, *(sorted(folder.glob("*.stl")) if folder else [])]
        if old := [str(f.relative_to(out_dir)) for f in there if f.is_file() and f not in made]:
            report["warnings"].append(f"left from an earlier build, not part of this one: {', '.join(old[:8])}")
        if design_path:
            shown = {**report, "warnings": report["warnings"] + report.get("clashes", [])}
            try:
                design_path.write_text(json.dumps(design(assembly, plans, named_sizes(source), shown), separators=(",", ":")))
            except Exception as exc:  # the card is extra: the part itself is built
                report["note"] = f"no design card: it could not be drawn ({type(exc).__name__}: {exc})"
        if views:
            report["image"] = picture(shape, views)
    return report


def inspect(args) -> dict:
    shape = load_step(args.file)
    box, solids = shape.bounding_box(), shape.solids()
    found, corners = features(shape)
    report = {
        "ok": True,
        "bbox": {"min": _point(box.min, 3), "max": _point(box.max, 3), "size": _point(box.size, 3)},
        "volume_mm3": round(float(shape.volume), 2),
        "valid": bool(shape.is_valid),
        "holes": feature_lines(found, "H", 60),
        "cylinders": feature_lines(found, "C", 60),
        "rounded_corners": corners,
        "flat_faces": flats(shape),
        "other_faces": dict(
            Counter(f.geom_type.name.lower() for f in shape.faces() if f.geom_type.name not in ("PLANE", "CYLINDER"))
        ),
        "as_printed": printability(shape),
    }
    if len(solids) > 1:
        report["solids"] = _pieces(shape, 20)[1]
    if args.against:
        report["fit"] = [{"file": str(p), **fit(shape, load_step(p))} for p in args.against]
    if args.compare_to:
        report["change"] = _finish_compare(_start_compare(args.compare_to, args.file))
    return report


def look(args) -> dict:
    zoom = json.loads(args.zoom) if args.zoom else None
    return {"ok": True, "image": picture(load_step(args.file), args.views, [load_step(p) for p in args.with_], zoom)}


def parse_args(argv):
    p = argparse.ArgumentParser(description="Build a build123d part and export STEP + STL.")
    p.add_argument("--source", required=True, type=Path, help="absolute path to the part .py file")
    p.add_argument("--out-dir", required=True, type=Path, help="absolute directory for the outputs")
    p.add_argument("--name", help="output base name (default: the source file's stem)")
    p.add_argument("--views", type=parse_views, help="JSON list of views to draw")
    p.add_argument("--design", type=Path, help="absolute path to write the design card's JSON to")
    p.add_argument("--timeout-s", type=int, default=120)
    return p.parse_args(argv)


def parse_command(argv):
    p = argparse.ArgumentParser(description="Measure, draw or compare finished parts (STEP files).")
    commands = p.add_subparsers(dest="command", required=True)
    c = commands.add_parser("inspect")
    c.add_argument("--file", required=True, type=Path)
    c.add_argument("--against", type=Path, action="append", default=[])
    c.add_argument("--compare-to", type=Path)
    c.set_defaults(run=inspect)
    c = commands.add_parser("look")
    c.add_argument("--file", required=True, type=Path)
    c.add_argument("--views", required=True, type=parse_views)
    c.add_argument("--with", dest="with_", type=Path, action="append", default=[])
    c.add_argument("--zoom", help='JSON: {"at": [x, y, z], "size": mm}')
    c.set_defaults(run=look)
    c = commands.add_parser("compare")
    c.add_argument("--old", required=True, type=Path)
    c.add_argument("--new", required=True, type=Path)
    c.set_defaults(run=lambda args: {"ok": True, **compare(load_step(args.old), load_step(args.new))})
    c = commands.add_parser("clashes")
    c.add_argument("--folder", required=True, type=Path)
    c.set_defaults(run=run_clashes)
    for command in commands.choices.values():
        command.add_argument("--timeout-s", type=int, default=120)
    return p.parse_args(argv)


def script_traceback(exc, source) -> str:
    """The traceback from the agent's own file on: the frames above it are this worker's."""
    tb = exc.__traceback__
    while tb and source and tb.tb_frame.f_code.co_filename != str(source):
        tb = tb.tb_next
    return "".join(traceback.format_exception(type(exc), exc, tb or exc.__traceback__, chain=False))


def failure(message: str, tb: str = "", printed: str = "") -> dict:
    tail = "\n".join(tb.rstrip().splitlines()[-15:]) if tb else ""
    answer = {"ok": False, "error": message, "traceback_tail": tail}
    if printed:
        answer["output"] = printed
    return answer


def run_build(args, printed) -> dict:
    source = args.source.resolve()
    if not source.is_file():
        raise BuildError(f"source file not found: {source}")
    if source.suffix != ".py":
        raise BuildError(f"source must be a .py file: {source}")
    name = args.name or source.stem
    if not NAME_RE.match(name):
        raise BuildError(f"invalid --name {name!r}: use letters, digits, '_', '-', '.'")
    report = build(source, args.out_dir.resolve(), name, printed, args.views, args.design)
    if text := printed_text(printed):
        report["output"] = text
    return report


def answer(argv) -> dict:
    """Run one command. Every outcome is an answer, including the script's own sys.exit."""
    building = not argv or argv[0].startswith("-")
    source = None
    with tempfile.TemporaryFile() as printed:
        try:
            try:
                args = (parse_args if building else parse_command)(argv)
            except SystemExit:
                usage = "usage: cad_build.py --source /abs/part.py --out-dir /abs/dir, or inspect, look or compare"
                raise BuildError(usage) from None
            if args.timeout_s <= 0:
                raise BuildError("--timeout-s must be positive")
            source = args.source.resolve() if building else None
            signal.signal(signal.SIGALRM, _on_alarm)
            signal.alarm(args.timeout_s)
            result = run_build(args, printed) if building else args.run(args)
            signal.alarm(0)
            return result
        except KeyboardInterrupt:
            raise
        except BaseException as exc:
            signal.alarm(0)
            said = printed_text(printed)
            if isinstance(exc, BuildError):
                return failure(str(exc), printed=said)
            what = f"the script called sys.exit({exc.code!r})" if isinstance(exc, SystemExit) else None
            return failure(what or f"{type(exc).__name__}: {exc}", script_traceback(exc, source), said)


def main() -> int:
    # The kernel prints to stdout too, and at exit, after everything else. So the answer gets a stdout of its own.
    channel = os.fdopen(os.dup(1), "w", encoding="utf-8")
    os.dup2(2, 1)
    sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    result = answer(sys.argv[1:])
    print(json.dumps(result), file=channel, flush=True)
    return 0 if result["ok"] else 1


if __name__ == "__main__":
    sys.exit(main())
