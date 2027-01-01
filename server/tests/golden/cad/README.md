# Goldens of the CAD worker

What `server/workers/cad/cad_build.py` does, recorded so a C worker can be checked against it. Recorded 2026-12-27 with
build123d 0.14.0, OCP 8.0.1.1 (`cadquery_ocp_novtk`), Python 3.12.14, numpy 2.5.5, Pillow 13.0.0 (FreeType 2.14.3).

```
python3 compare.py WORKER_COMMAND...          # python3 standard library only; about 2 minutes with 8 jobs
python3 compare.py ~/.local/share/physical-tools/workers/cad/.venv/bin/python ../../../workers/cad/cad_build.py
python3 compare.py --only inspect,look,compare,clashes ./cad-worker    # what needs no Python source
~/.local/share/physical-tools/workers/cad/.venv/bin/python record.py [--out DIR] [case ...]    # record again
```

`record.py` and `dump.py` run the Python worker; `corpus.py` holds every case's source. `compare.py` reads only
`cases/`.

**Changed on 2026-12-31**, for macOS and Windows: where walls or pieces are equally thick or large, their order came from
how the kernel happened to list them, which differs between computers. Now they are sorted by place. That changed the
order in `fillets_chamfers`, `odd_faces` and `overhangs` (`inspect0.json`) and `row_plain` (both `compare_*.json`),
nothing else. Triangle counts may differ by 1 % between versions of the kernel and between processors.

## The cases

```
cases/<name>/case.json       files to create in the work folder, and the runs in order with their argv
cases/<name>/<run>.json      {"exit": n, "answer": <the last stdout line>}
cases/<name>/<run>.png       the picture; in the JSON, image.data is replaced by image.png = file name
cases/<name>/model/          part.step (what the build wrote), shape.brep, stl.json (stats of every STL),
                             design.json.gz; for an assembly scene.json and clashes/{job.json, <kind>.brep}
```

Placeholders in `argv` and answers: `{WORK}` the case's temporary folder (`src/`, `out/`), `{CASE}` the case folder,
`{CORPUS}` `cases/`, `{SITE}`/`{PYLIB}`/`{WORKER}` Python's and the worker's folders. `inspect` and `look` runs read the
golden STEP, so they can be checked without a working `build`. A build answer has one extra key, `files`: everything in
the out folder afterwards (so a leftover `.cad-build-*` shows).

`shape.brep` is the result shape in OpenCASCADE's text format, version 3, no triangles. 7.9.3 reads it.
`scene.json` is what the script run hands to the geometry code for an assembly (kinds, instances, plans, `print_as` as
poses); the kinds' BREPs are `clashes/<i>.brep`.

Run ids: `build`, `build_plain` (the same without `--views`/`--design`), `inspect<i>`, `look<i>`,
`compare_<old>_<new>`, `clashes`.

Branches **not** covered: the design card's "names only up to 1500 faces / edges only up to 4000" limits and the second,
coarser meshing over 600000/kinds triangles; the warning "the STL holds X mm3 but the solid Y"; the fit note "the
overlap could not be worked out"; `unchecked` clashes, "it took over N s" and "it crashed" from a child (they depend on
time or a kernel hang); "holes and walls could not be read"; ASCII STL reading (the worker only reads its own binary).

## What is deterministic

Everything was recorded twice on one machine with 6 cases in parallel. All JSON, PNG, BREP, `design.json` and STL
statistics (with the STL's sha256) were **byte-identical**. Only the STEP files differed: the `FILE_NAME` time stamp,
and in a coloured assembly the order (so the numbering) of the `COLOUR_RGB` entities. `clashes` has a 25 s time budget,
so a loaded or slow machine can report `unchecked` where this recording has none.

### System OpenCASCADE 7.9.3 against these 8.0.1 results

Measured with `DRAWEXE` over the 69 recorded `shape.brep` (not with a C worker):

| quantity | largest difference seen |
|---|---|
| volume (`vprops`) | 2e-6 relative |
| surface area (`sprops`) | 4e-6 relative |
| optimal bounding box | 3e-5 mm |
| triangles of the STL mesh (`incmesh 0.01 -angular 5.73 -relative 1`) | 0 |
| validity (`checkshape` against `valid`) | none |

Not measured on 7.9.3: booleans (`fit`, `compare`, `clashes`, sections), STEP writing, the classifiers and ray
intersections, and the finer pictures. The tolerances below leave room for those; widening one needs a reason.

### Tolerances (`compare.py`)

A number passes within the absolute **or** the relative bound. Rounded fields need at least one unit of their rounding.

| field | rounded to | abs | rel |
|---|---|---|---|
| `volume_mm3`, `solid_mass_pla_g`, `overlap_mm3` | 2-3 or raw | 0.011 | 1e-5 (overlap 1e-4) |
| `area_mm2` | 1 or raw | 0.11 | 1e-5 |
| `mm3` (pieces, clashes) | 1-3 | 0.11 | 1e-4 |
| `bed_contact_mm2` | 1 | 0.11 | 1e-4 |
| `triangles` (report) | | 4 | 0.05 |
| `bbox`, `min`, `max`, `size`, `at` | 2-4 | 0.011 | |
| `gap_mm`, `nearest_mm`, thinnest wall `mm` | 3 | 0.0021 | |
| clash `from` | 3 | 0.0011 | |
| `place`, `frames` (poses) | 6 | 2e-6 | |
| numbers inside texts | 0-3 | 0.011 | 1e-5 |
| STL: triangles / box / volume / watertight | | 4 or 5 % / 0.011 / 0.5 or 0.3 % / equal | |
| design mesh: faces / triangles / box / area, edge length / volume | | equal / 15 % / 0.011 / 1 % / 2 % | |

Everything else (booleans, counts, keys, names, the text around numbers, exit code, `output`, `error`) must be equal.
Special rules: `overhangs`, `solids`, `material_added`, `material_removed`, `overlaps_at`, `gaps` and `at_rest` are
matched in any order (equal sizes can tie); `thinnest_walls` compares thicknesses in order and `at` only where one wall
alone has that thickness; the thin-wall warning compares thicknesses only; of `traceback_tail` only the last line.
`thin_walls`, `gaps` and `clashes` sample fixed (u, v) points and times, so the sampling must be copied exactly.

The STEP a build writes is checked by its `PRODUCT` names and by running the candidate's `inspect` on it against
`inspect0.json`. STL sha256 is recorded but not compared.

### Pictures

Same width and height, and at most **0.5 %** of pixels differ by more than **48** (of 255) in any channel. Compared as
decoded RGB, so palette and compression do not matter. Identical for Python against itself. It catches a wrong view,
scale, cut or colour (tested: a swapped picture differs in 39-64 %), but **not** a single missing hole label or ruler
number (about 0.03 %). Text is Pillow's `load_default`: Aileron Regular (TrueType embedded in `PIL/ImageFont.py`) through
FreeType, at 18 px (title) and 14 px. A C version needs that font and FreeType, or the share will have to rise; the
downscale is Pillow's LANCZOS from twice the size.

## The contract with the server

Server: `server/crates/physical-tools/src/tools/cad.rs`.

### Command line

```
cad_build.py --source /abs/part.py --out-dir /abs/dir [--name part] [--views JSON] [--design /abs/design.json] [--timeout-s 120]
cad_build.py inspect --file F.step [--against G.step ...] [--compare-to OLD.step] [--timeout-s N]
cad_build.py look    --file F.step --views JSON [--with G.step ...] [--zoom '{"at":[x,y,z],"size":mm}'] [--timeout-s N]
cad_build.py compare --old A.step --new B.step        (internal child)
cad_build.py clashes --folder DIR                     (internal child)
```

No arguments, or a first argument starting with `-`, means build. `--views` is a JSON list of 1 to 4 of `front back
right left top bottom iso iso_back iso_below` or `^([xyz])=(-?\d+(\.\d+)?)$`. `--name` (default: source stem) matches
`^[A-Za-z0-9_][A-Za-z0-9_.-]{0,99}$`.

The server: runs `<python> <script> <args> --timeout-s 180`, stdin null, stdout and stderr piped, in its own process
group; after 180 s it sends SIGKILL to the group. It passes `--out-dir` = the source's folder, always `--design` (a
temporary file it reads back and stores), `--name` (1-64 of `[A-Za-z0-9_-]`) and `--views` if given, at most 8
`--against`/`--with`, only `.step`/`.stp` paths, `--zoom` with `size > 0`. It reads the last non-empty stdout line as
JSON; a non-zero exit forces `ok: false`; with no JSON it shows the last 4096 bytes of stderr. It uses `name`, `stl`
(read and stored; required unless `parts` is an array), `bbox.size`, `volume_mm3`, `solid_mass_pla_g`, `warnings`,
`parts`, `clashes`, `triangles`, `solids`, `watertight`, `valid`, and from a failure `error`, `traceback_tail`, `output`.

### Answer and exit code

One JSON object, one line, on the original stdout: fd 1 is duplicated first, then fd 2 is put on fd 1, so nothing else
(kernel prints, atexit) reaches the server's stdout. Python's `json.dumps` default: non-ASCII as `\uXXXX`, `NaN` and
`Infinity` possible. Exit 0 if `ok`, else 1.
Failure: `{"ok":false,"error","traceback_tail"[,"output"]}`. `traceback_tail` = the last 15 lines of the traceback,
starting at the first frame in the script's own file (all of it if none), without chained causes; `""` for the
worker's own `BuildError`. `error` is the message, `Type: message`, or `the script called sys.exit(code)`.
`output` = the last 4000 characters (from the last 16000 bytes, UTF-8 with replacement, `ESC[...m` removed, stripped;
`...` in front if cut) of what reached fd 1 while the script ran; present only if not empty.

### Running the script

`cwd` = the source's folder, which is put first on the import path; run as `__main__`. Result: variable `result`, else
`part`, else the only Part/Compound/Solid (a `BuildPart` gives its `.part`) among variables not starting with `_`,
counted by object. Also read from its variables: `moves`, `steps`, `buy`, `tools`, `print_as`; and from its **text**
(Python AST) the named sizes: top-level `NAME = <int or float literal expression>`, one target, no `_` prefix, no bool,
the rest of the line after `#` as `note` (80 characters), first 30. Limits and every message: see `read_plans`,
`_motion`, `Assembly` in the worker; the `plan_*` cases record them.

### Timeouts and child processes

- `--timeout-s` is a `SIGALRM`, acted on between Python bytecodes only: a long kernel call ends first. `<= 0` is an error.
- `compare` child: started when `<out>/<name>.step` already exists (old = it, new = the staged STEP), and by
  `inspect --compare-to`. Waited for 25 s, then killed: `change = {"note": "not compared with the last build: it took
  over 25 s"}`; no JSON: `... it crashed`; a failed child: its `error` after the colon.
- `clashes` child: assemblies only; the folder has `<i>.brep` per kind and `job.json` `{"kinds": n, "instances":
  [[kind, 4x4 matrix as lists]], "moves": [...]}`. Waited for 40 s. Its own budget is 25 s; pairs it had no time for
  are counted in `unchecked`. Moves are sampled at `t` = 0.14, 0.217, 0.419, 0.496, 0.574, 0.776, 0.853, 1.0. Overlap
  counts above 0.5 mm3 (in a move: above the overlap at rest + 0.5). Failure: `clashes = ["not checked: <why>"]`.
- Children run `sys.executable <worker> ...`, stdin and stderr null, stdout piped; still running ones are killed on the
  way out. Their answer is the last stdout line; `ok` is removed.

### Files a build writes

Into `out-dir` (created if missing), via a temporary folder `.cad-build-*` inside it, moved in only at the end, so a
failed build changes nothing: `<name>.step`, and `<name>.stl` (one part) or `parts/<part>.stl` for every part not in
`buy` plus `<name>-plate.stl` when at least 2 pieces fit on 244 x 244 mm with 6 mm gaps (`lay_out`; 80 zero bytes of
header, triangles copied from the part STLs, each piece moved to its corner with its lowest point at z=0, float32).
`<part>` = the label lowercased, runs outside `[a-z0-9]` to `-`, `-` stripped. Old STLs are not removed, only warned
about. `--design` is written last, compact separators; its failure only sets `note`.

## OpenCASCADE calls

"worker" = `cad_build.py` calls it through OCP; otherwise build123d 0.14.0 does it underneath. Arguments are exact.

### Shapes and topology

- **Faces, solids, edges** (`shape.faces()` etc.): `TopExp_Explorer(shape, TopAbs_FACE|SOLID|EDGE)`, duplicates
  removed by `TopTools_ShapeMapHasher` identity (same TShape and Location, orientation ignored), order of **first**
  occurrence but the orientation of the **last** (build123d fills a dict). So not quite `TopExp::MapShapes`, which keeps
  the first: it can matter for edges, whose direction follows orientation. `edges()` leaves out
  `BRep_Tool::Degenerated`. Face and edge numbering (`face_names`, `faces`, ties in sorting) follows this order.
- **Iterating a compound** (`list(shape)`): `TopoDS_Iterator`, direct children. "Empty" = a compound without children.
- **`TopoDS_Compound` building**: `TopoDS_Builder::MakeCompound` + `Add`. An assembly's compound is rebuilt from its
  children (each with its own Location), keeping the compound's Location.
- **Placement**: `Pos(...)`/`Rot(...)`/`Location` is a `gp_Trsf` in a `TopLoc_Location` (`Rot` = intrinsic XYZ Euler,
  `gp_Quaternion::SetEulerAngles(gp_Intrinsic_XYZ)`). `L * shape` and `shape.moved(L)` are `TopoDS_Shape::Moved(L)`
  (composed on the left of the existing location, geometry shared); `move` is `Move`; product is
  `TopLoc_Location::Multiplied`; `inverse` is `Inverted`. Leaves of an assembly: `place = parent_place *
  shape.Location()`. A part in its own coordinates: `shape.Located(TopLoc_Location())`. Same part twice:
  `TopoDS_Shape::IsPartner` and same label. Poses: `Location::Transformation().GetRotation()` / `TranslationPart()`,
  each rounded to 6. A 4x4 back to a shape: `gp_Trsf::SetValues` (12 numbers, row major), then `Moved`.
- **Solid inside out** is only the sign of the volume. `Solid(wrapped.Reversed())` is how the corpus makes one.

### Measurements

- **Bounding box** (`bounding_box()`, everywhere): `BRepTools::Clean(shape)` first (drops any mesh, so it affects what
  is meshed later), then `BRepBndLib::AddOptimal(shape, box)` with its defaults (`useTriangulation=true`,
  `useShapeTolerance=false`); `Bnd_Box::GetXMin` etc.; a void box is all zeros. Diagonal = `sqrt(SquareExtent())`.
- **Volume** (`shape.volume`): for a `Solid`, `BRepGProp::VolumeProperties(shape, props)`, `Mass()`. For a `Compound`
  (most results): take every compound in it (explorer `TopAbs_COMPOUND`, itself included), and of each only the
  **direct** children (`TopoDS_Iterator`): sum the volume of those that are solids, then of those that are free shells.
  A free shell counts only if manifold, as `ShapeFix_Solid().SolidFromShell(shell)` measured the same way, else 0.
- **Area**: `BRepGProp::SurfaceProperties(shape, props)`, `Mass()`.
- **Edge length**: `BRepGProp::LinearProperties(edge, props)`, `Mass()`.
- **Valid** (`is_valid`): empty is true, else `BRepCheck_Analyzer chk(shape); chk.SetParallel(true); chk.IsValid()`.
- **Distance** (`part.distance_to(other)`): `BRepExtrema_DistShapeShape`, `LoadS1`, `LoadS2`, `Perform`, `Value`.
- **Face center** (`face.center()`, only for `_face_name` of other surfaces): if `GeomLib_IsPlanarSurface(surface,
  1e-6).IsPlanar()` the centre of mass of `BRepGProp::SurfaceProperties`, else `surface->Value` at the middle of
  `BRepTools::UVBounds`.
- **Geometry type**: `BRepAdaptor_Surface(face).GetType()` / `BRepAdaptor_Curve(edge).GetType()`; names are
  lowercased `plane cylinder cone sphere torus bezier bspline revolution extrusion offset other`.

### Surfaces, rays, points (worker)

- `BRepAdaptor_Surface(face)`; `D1(u, v, p, du, dv)`; normal = `du x dv`, none if length < 1e-12, negated when
  `face.Orientation() == TopAbs_REVERSED`. `FirstUParameter` etc. (flats, rounds), `BRepTools::UVBounds(face)`
  (sampling; skipped when any bound is 1e6 or more).
- `Cylinder()`: `Radius`, `Axis().Direction()/Location()`, `Position()`; `Cone()`: `SemiAngle`, `RefRadius`,
  `Position().Location/Direction/XDirection/YDirection`. "small bore" = `GetType()` is cylinder and radius <= 5.
- Point on a face: `BRepClass_FaceClassifier::Perform(face, gp_Pnt2d(u, v), 1e-6)`, `State() == TopAbs_IN`, at
  `n x n` cell centres.
- Rays: `IntCurvesFace_ShapeIntersector::Load(shape, 1e-6)`; `PerformNearest(gp_Lin(start, dir), 1e-5, limit)`;
  `IsDone`, `NbPnt`, `Face(1)`, `UParameter(1)`, `VParameter(1)`, `WParameter(1)`.
- Point in solid: one `BRepClass3d_SolidClassifier(solid)` per solid, `Perform(point, 1e-6)`, `State() == TopAbs_IN`.

### Booleans

`a & b` (common), `a - b` (cut), used in `fit`, `compare`, `clashes` and sections, each only if the boxes meet.

- `BRepAlgoAPI_Cut` / `BRepAlgoAPI_Common`; `SetArguments`, `SetTools`, `SetRunParallel(true)`, `Build`, `Shape()`. No
  fuzzy value, no glue. Cut: arguments = `a` (the whole compound), tools = `b`.
- Common is done **pairwise**: every top-level element of `a` with every top-level element of `b` (an assembly's
  children placed globally, a plain compound's direct children, recursively down to solids), each pair one
  `BRepAlgoAPI_Common`; results are expanded (compounds dissolved, shells to faces), duplicates dropped, several put
  into one compound.
- After every boolean: `ShapeUpgrade_UnifySameDomain u(result, true, true, true); u.AllowInternalEdges(false);
  u.Build(); u.Shape()` (a failure keeps the uncleaned shape). `&` cleans the final result a second time. Then a
  compound with one child is unwrapped, recursively.
- `_pieces`: the solids of the result with `|volume| > 1e-3`, largest first.
- Section: `box` = bounding box grown by 1; the half is `shape & Box`, where Box is
  `BRepPrimAPI_MakeBox` of the grown box clipped at the cut (for `y` the part above `at` is kept, for `x` and `z` below),
  built centred at the origin and moved there. Side <= 1e-6, or no solid left: nothing is drawn.
- The fillets, extrudes and so on in the sources are the agent's script, not the worker.

### Meshing

- STL (`export_stl`): `BRepMesh_IncrementalMesh(shape, 0.01, /*relative*/true, /*angle*/0.1, /*parallel*/true)`,
  `Perform()`; `StlAPI_Writer w; w.ASCIIMode() = false; w.Write(shape, path)`. The same face's earlier mesh may be
  reused unless cleaned (the bounding box call cleans).
- Overhangs: `BRepMesh_IncrementalMesh(shape, 0.05, false, 0.2, true)`.
- Pictures: `(shape, max(0.002, 0.25/scale), false, 0.15 if under 300 faces else 0.5, true)`. **No** `Clean` first
  except the one the bounding box does, so what mesh a shape already has matters; `features()`/`picture()` order is in
  the source.
- Design card: `BRepTools::Clean`, then `(shape, t, false, 0.25, true)`, `t = max(0.02, diagonal/1500)`, again with
  `5t` if over `600000 // kinds` triangles.
- Reading: `BRep_Tool::Triangulation(face, loc)`; `NbNodes`, `Node(i).Transformed(loc)`, `NbTriangles`,
  `Triangle(i).Get()`; winding reversed for reversed faces.
- Outlines (`_edges`): each edge once, skipping `BRep_Tool::Degenerated` and seams `BRep_Tool::IsClosed(edge, face)`
  (the edge is marked seen before that test). A line gives 2 points, else `n = int(min(96, max(8, length/step)))`
  points at equal **arc length**: `BRepAdaptor_Curve`, `L = GCPnts_AbscissaPoint::Length(c)`,
  `GCPnts_AbscissaPoint(c, L*f, c.FirstParameter()).Parameter()`, `c.Value(p)`, with `f` -> `1 - f` for a reversed edge.

### STEP and BREP

- **Write** (`export_step`): `TDocStd_Document("XmlOcaf")`, `XCAFApp_Application::GetApplication()->InitDocument`,
  `XCAFDoc_DocumentTool::SetLengthUnit(doc, 0.001)`, `ShapeTool`, `ColorTool`, `shape_tool->SetAutoNaming(true)`; in
  pre-order: root `AddShape(shape, false)`, children `AddComponent(parentLabel (referred label if a reference),
  shape)`; names with `TDataStd_Name::Set` on the label and its referred shape (unlabelled nodes under a labelled one
  get `name-0`, `name-1`...); colours `SetColor(label, color, XCAFDoc_ColorGen)` (RGBA from sRGB:
  `Quantity_Color(r, g, b, Quantity_TOC_sRGB)`), for a childless `Part` also on each solid as a sub-shape with
  `XCAFDoc_ColorSurf`; `UpdateAssemblies`. Then message printers to `Message_Fail`;
  `STEPCAFControl_Writer(new XSControl_WorkSession, false)`, `SetColorMode/SetLayerMode/SetNameMode(true)`;
  `APIHeaderSection_MakeHeader`: `SetName(label)` if any, `SetOriginatingSystem("build123d")`;
  `STEPCAFControl_Controller::Init`, `STEPControl_Controller::Init`, `IGESControl_Controller::Init`;
  `Interface_Static::SetIVal("write.surfacecurve.mode", 1)`, `("write.precision.mode", 0)`;
  `Transfer(doc, STEPControl_AsIs)`; `Write(path) == IFSelect_RetDone`. Details: `exporters3d.py:81-520`.
- **Read** (`import_step`): `TDocStd_Document("XCAF")`, `STEPCAFControl_Reader`, `SetNameMode/SetColorMode/
  SetLayerMode(true)`, `ReadFile`, `Transfer(doc)`; `shape_tool->GetFreeShapes`; per label: referred shape if a
  reference, `IsAssembly` -> compound of its `GetComponents` (recursive), else `GetShape`; then `Move` by the label's
  `GetLocation`. One free shape is returned as is, several as a compound; a one-child wrapper with the same name (or
  `=>[...]`) at identity is unwrapped. The worker ignores names and colours of what it reads. A missing file is
  `FileNotFoundError: <path>`; no solids is `<file> contains no solid`; a suffix other than `.step/.stp` is refused.
- **BREP** (clash children): write `BRepTools::Write(shape, path, /*triangles*/true, /*normals*/false,
  TopTools_FormatVersion_CURRENT)`; read `BRepTools::Read(shape, path, BRep_Builder())`.

## Things a C worker has to decide first

- **The sources are Python (build123d).** `build`, the plans, `print_as`, the named sizes, `output` and tracebacks all
  come from running Python. OpenCASCADE and C cannot replace that. The boundary this corpus offers: a small Python
  runner hands over BREP + `scene.json`, and C does the rest.
- Messages that hold Python values (`{value!r}`, type names such as `Box`, `tuple`, `int`) are part of the answers.
- numpy behaviour is in the numbers: `round` half to even, stable sorts where the source sorts with Python's `sorted`,
  the rasteriser's `floor/ceil`, `Image.quantize(128, dither=NONE)`.
