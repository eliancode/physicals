# physical-cad-worker

Runs an agent's build123d file and exports `<name>.step` and `<name>.stl` next to it, then prints measurements
as JSON. A design of several parts gets one STL per part, one with all of them on a plate, and a check for collisions. It also measures and draws finished parts. The Rust server runs it as a child process; agents never run it themselves. Pinned: build123d 0.14.0, Python 3.12.

Setup: `./setup.sh` (needs [uv](https://docs.astral.sh/uv/); creates `.venv`, prints its python path). Tests: `.venv/bin/python -m pytest -q`.

```
.venv/bin/python cad_build.py --source /abs/path/part.py --out-dir /abs/dir [--name part] [--views '["iso"]'] [--design /abs/design.json]
.venv/bin/python cad_build.py inspect --file /abs/part.step [--against /abs/phone.step ...] [--compare-to /abs/old.step]
.venv/bin/python cad_build.py look --file /abs/part.step --views '["iso", "y=0"]' [--with /abs/phone.step ...] [--zoom '{"at": [0, 0, 5], "size": 10}']
```

Each takes `--timeout-s` (default 120).

- Result: the module-level `result`, else `part`, else the single Part/Compound/Solid at module level (a `BuildPart` works too).
- stdout: exactly one JSON object. What the script prints, and what the CAD kernel prints under it, comes back as `output` (the last 4000 characters), also when the build fails.
- Success: `{"ok": true, "name", "step", "stl", "bbox": {"min","max","size"}, "volume_mm3", "area_mm2", "solids", "valid", "watertight", "triangles", "solid_mass_pla_g", "warnings": [...], "holes", "cylinders", "rounded_corners", "change", "output", "image"}`. `solid_mass_pla_g` is an upper bound (solid, 1.24 g/cm^3).
- `change` compares with the `<name>.step` that was there before: volume, where material was added and removed, which holes and cylinders went or came, or `same_shape`. It runs in a process of its own, at most 25 s, since a boolean between two near-identical solids can hang in the kernel.
- Several parts: `result` is a `Compound` whose children all have a `label`. Instead of `stl`, `solids`, `valid`, `watertight` and `triangles` the report has `parts` (each with its size, holes, warnings and `stl` in `parts/`, or `bought: true`), `plate` (`<name>-plate.stl`, every printed part side by side, or a `note` when they do not fit), `clashes`, `moves` and `steps`. A part's file is in its own coordinates, before any `Pos` or `Rot`; `print_as` turns it.
- The source may define `moves`, `steps`, `buy`, `tools` and `print_as` (see "assemblies" in `cad_build.py`, and the example). Wrong entries fail the build; other variables that happen to have such a name are left alone.
- `clashes` runs in a process of its own, at most 40 s: every pair of parts at rest, and at eight places of each move. Overlaps up to 0.5 mm³ do not count.
- `--design` writes what the design card draws, as one JSON document: a mesh per different part with its CAD faces and outline, where each part stands, and the moves, steps and named sizes. If that fails, the build still counts and `note` says why.
- `image` is a PNG (`mime_type`, base64 `data`), drawn in software: no display, GPU or VTK.
- `inspect` adds the flat faces, overhangs, thinnest walls and, per `--against` file, the overlap and the smallest and largest gap at each of its faces. Gaps and walls are sampled over each face, so a thin spot between samples can be missed.
- Failure, exit code 1: `{"ok": false, "error": "...", "traceback_tail": "..."}`.
- Warnings: invalid shape, a solid turned inside out, an STL that does not match the solid, not watertight, more than one solid, walls too thin for a 0.4 mm nozzle, any dimension over 256 mm (bed), any dimension under 0.4 mm.
- A failed build leaves the last good `.step` and `.stl` alone.
- `--timeout-s` is checked between Python steps; a single long OCC call finishes before it takes effect.

Examples: `examples/bracket.py` (40 x 20 x 30 mm L-bracket, two 3.4 mm holes, fillet) and `examples/hinged_box.py` (box, lid, hinge pin and two bought magnets, with a move and four building steps).
