"""Record what a worker's script run hands on to the geometry code: run with the worker's python by record.py.

    python dump.py <cad_build.py dir> <source.py> <out dir>

Writes shape.brep, and scene.json with the parts, their places and the plans, each part's shape as kind-<i>.brep; for an
assembly also clashes/ exactly as the worker hands it to its child process.
"""

import json
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, sys.argv[1])
import cad_build as w  # noqa: E402
from OCP.BRepTools import BRepTools  # noqa: E402
from OCP.Message import Message_ProgressRange  # noqa: E402,F401
from OCP.TopTools import TopTools_FormatVersion  # noqa: E402

source, out = Path(sys.argv[2]), Path(sys.argv[3])


def brep(shape, path):
    BRepTools.Write_s(shape.wrapped, str(path), False, False, TopTools_FormatVersion.TopTools_FormatVersion_VERSION_3)


with tempfile.TemporaryFile() as printed:
    shape, namespace = w.run_source(source, printed)
if not shape.solids():
    sys.exit(0)
out.mkdir(parents=True, exist_ok=True)
brep(shape, out / "shape.brep")
try:
    assembly = w.Assembly(shape, source.stem)
    plans, plan_warnings = w.read_plans(namespace, assembly)
    print_as = w.read_print_as(namespace, assembly)
except w.BuildError:
    sys.exit(0)
if not assembly.several:
    sys.exit(0)
scene = {
    "kinds": [{"name": k.name, "count": k.count, "colour": k.colour} for k in assembly.kinds],
    "instances": [{"kind": i.kind, "place": w._pose(i.place)} for i in assembly.instances],
    "plans": plans,
    "plan_warnings": plan_warnings,
    "print_as": {name: w._pose(place) for name, place in print_as.items()},
}
(out / "scene.json").write_text(json.dumps(scene, indent=1))
clash = out / "clashes"
clash.mkdir(exist_ok=True)
for i, kind in enumerate(assembly.kinds):
    brep(kind.shape, clash / f"{i}.brep")
job = {
    "kinds": len(assembly.kinds),
    "instances": [[i.kind, w._matrix(w._pose(i.place)).tolist()] for i in assembly.instances],
    "moves": plans["moves"],
}
(clash / "job.json").write_text(json.dumps(job))
