#!/usr/bin/env python3
"""Fake CAD worker, run as `<this> <script> <args...>` or, by the tests in C, as `<this> build|inspect|look <args...>`. A `behave:<word>` in the input file picks what it does."""
import json, os, re, sys, time
args = sys.argv[1:] if sys.argv[1] in ("build", "inspect", "look") else sys.argv[2:]
home = os.environ["HOME"] + "/.."
with open(home + "/cad.log", "a") as f:
    f.write(json.dumps(args) + "\n")


def opt(name, default=None):
    return args[args.index(name) + 1] if name in args else default


building = args[0] == "build" or args[0].startswith("-")  # physical-cad names the command, cad_build.py did not
source = opt("--source") if building else opt("--file")
text = open(source).read()
m = re.search(r"behave:(\w+)", text)
behave = m.group(1) if m else "ok"
if behave == "garbage":
    print("this is not json")
    sys.exit(0)
if behave == "silent":
    print("boom on stderr", file=sys.stderr)
    sys.exit(2)
if behave == "error":
    print("noise before the answer")
    print(json.dumps({"ok": False, "error": "NameError: name 'Boxx' is not defined", "traceback_tail": "  File \"part.py\", line 2\n    Boxx(1)", "output": "width 10"}))
    sys.exit(0)
if behave == "bare_error":
    print(json.dumps({"ok": False}))
    sys.exit(0)
if behave == "exit1":
    print(json.dumps({"ok": True, "error": "killed late"}))
    sys.exit(1)
if not building:
    print(json.dumps({"ok": True, "command": args[0], "holes": [{"id": "H1", "diameter_mm": 5.0}], "image": {"mime_type": "image/png", "data": "iVBORw0KGgo="} if args[0] == "look" else None}))
    sys.exit(0)

out, name = opt("--out-dir"), opt("--name") or os.path.splitext(os.path.basename(source))[0]
step, stl = f"{out}/{name}.step", f"{out}/{name}.stl"
open(step, "w", newline="\n").write("ISO-10303-21;\nHEADER;\nENDSEC;\n" + ("behave:ok\n"))
solid = "solid part\n facet normal 0 0 1\n  outer loop\n   vertex 0 0 0\n   vertex 10 0 0\n   vertex 0 10 0\n  endloop\n endfacet\nendsolid part\n"
open(stl, "w", newline="\n").write(solid)
report = {"ok": True, "name": name, "step": step, "stl": stl, "bbox": {"size": [10.0, 20.5, 3.125]}, "volume_mm3": 640.625,
          "solid_mass_pla_g": 0.794, "warnings": ["thin wall"], "triangles": 12, "solids": 1, "watertight": True, "valid": False}
if behave == "assembly":
    del report["stl"]
    report.update(parts=[{"name": "a"}, {"name": "b"}], clashes=[], bbox={})
if behave == "no_stl":
    del report["stl"]
if behave == "lost_stl":
    report["stl"] = out + "/nothing.stl"
if behave in ("ok", "assembly") and "--design" in args:
    open(opt("--design"), "w").write(json.dumps({"format": "physical-design", "version": 1, "name": name, "parts": []}, separators=(",", ":")))
if "--views" in args:
    report["image"] = {"mime_type": "image/png", "data": "iVBORw0KGgo="}
print(json.dumps(report))
