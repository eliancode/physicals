# Goldens: `physical-sim-results`

What the Rust reference returns for simulation result files. Do not edit by hand.

Regenerate (deletes and rewrites `cases/`; two runs give identical bytes):

    cd server && cargo run --release -p physical-sim-results --example golden

Other crates also have an example called `golden`, and all of them build to `target/release/examples/golden`. If two
are built at the same time, check that the run ends with `814 cases`.

The generator is `crates/physical-sim-results/examples/golden.rs` with `golden_support/`. The crate has a dev-dependency
on `serde_json` with `preserve_order`, because the server is built with it: object keys are in insertion order.

## Layout

One directory per case, `cases/<group>/.../<name>/`: the input files, `args.json`, and the expected output. Run each
case **with its directory as the working directory** and pass the relative names in `args.json`: the paths appear in
error messages exactly as given.

| Group | What it covers |
|---|---|
| `vtk_xml` | `.vtu`/`.vtp`: every encoding (ascii, inline, appended raw/base64, zlib, UInt32/64, both byte orders), number types, text quirks, broken XML, lying headers (`lie32_*`, `lie64_*`), cut files, polyhedra |
| `vtk_legacy` | legacy `.vtk`, ASCII and BINARY, both CELLS forms, every attribute section, broken and cut files |
| `pvd`, `series`, `dispatch` | time series, multi-part `.pvd`, the choice of reader by extension (`.vtm` is **not** read) |
| `frd` | CalculiX: widths 5 and 10, several steps, every element type, binary refusal, every error, the ccx cantilever |
| `native_json` | the JSON result format, every rule, limits |
| `csv`, `stl` | every CSV form; binary and ASCII STL |
| `mesh`, `cut` | per mesh: the dataset read, outer surface and line strips, plane sections at 15 planes, a conversion |
| `streamlines` | fixed seeds, step sizes and velocity fields |
| `convert` | fields, components, deform, sections, streamlines, step thinning, context models, request errors |
| `pages` | how pages are packed (large results, layout only) |
| `math` | von Mises and principal values, cell-to-point, `pick_steps`, number formatting, a whole time series |

## `args.json` and the expected files

`op` says what to call:

| `op` | Rust function | `expected.json` |
|---|---|---|
| `read` | `convert::read_dataset(file)` | `{"dataset": ...}` or `{"error": ...}` |
| `read_stl` | `native::read_stl(file)` | `{"object": ...}` or error |
| `convert` | `convert::convert(request)` | the **exact bytes** the server stores (`serde_json::to_vec`), or error |
| `surface` | `mesh::boundary_surface`, `line_strips` | `triangles`, `cells`, `line_strips` |
| `cut` | `cut::plane_section` for each plane | `sections` |
| `streamlines` | `cut::streamlines` | the velocity used (copy it; do not recompute) and `lines` |
| `tensors`, `cell_to_point`, `pick_steps`, `format_numbers` | as named | values |

- **Dataset**: `points`, `cell_types`, `cell_offsets`, `connectivity`, `polyhedra` (by cell index), `steps`. In these
  hand-written shapes (dataset, cut, streamlines, math) NaN and infinity are the strings `"NaN"`, `"inf"`, `"-inf"`.
  In the stored result and pages they are `null`, as the server writes them.
- **Request**: `component` is `"auto"`, `"magnitude"`, `"von_mises"`, `"max_principal"`, `"min_principal"` or
  `{"index": i}`; `context` is `[label, file]` pairs.
- **`pages.jsonl`** (convert): one page per line, exact text, made as the server makes them: the stored bytes are read
  back, then `result::pages`. In `pages/`, each chunk's `data` is replaced by `{"len": n}` and `expected.json` is a
  summary (`number_count`, `bbox`, `notes`, `stored_bytes`).
- **`pages_error.txt`** instead of `pages.jsonl`: reading the stored bytes back failed (see below).
- **`generate`** in `args.json`: the input is not stored. Write `file` as each `[text, repeat]` part in order.
- **Errors**: `{"error": {"kind": "io"|"format"|"invalid"|"request", "message": ...}}`. When `stable_prefix` is there,
  the rest of the message comes from a Rust library (quick-xml, serde_json, base64, flate2): compare kind and prefix.
  Every other message should match byte for byte, including `(os error 2)` for missing files.
- `{"panic": ...}` would mean the Rust code panicked. No case does.

## Comparing

The order of everything is deterministic: cells, faces, vertices, triangles, strips and streamline points follow the
input order (hash maps are only used for lookup). **Compare exactly**: numbers as the same `f64`/`f32`, stored results
and pages byte for byte. That holds on the same machine type and libm; to get it in C:

- compile with `-ffp-contract=off` (Rust never fuses multiply and add), no `-ffast-math`;
- keep the order of operations and of sums as in the Rust source; `f64::max`/`min` ignore NaN, like `fmax`/`fmin`;
- `cbrt` (streamline step length), `acos` and `cos` (principal values) come from libm. If another libm is used, allow a
  relative 1e-12 there and nowhere else.

Number text (`math/format_numbers`):

- The stored result writes `f32` arrays with the shortest text for the **f32** (`0.1`); the pages write the same value
  widened to **f64** (`0.10000000149011612`). `f64` fields use the shortest f64 text, always with `.0` or an exponent.
- serde_json is built without `float_roundtrip`, so JSON numbers are **not** correctly rounded as `strtod` does it: it
  collects the digits into a `u64` (further digits only raise the exponent), converts that to `f64`, then multiplies or
  divides once by a power of ten. This shows in `native_json/float_parsing`, `series/time_*` and in pages (which are
  made from re-read numbers). VTK, `.frd`, CSV and STL text is correctly rounded (`strtod`/`strtof`, but without hex,
  and only ASCII space, tab, LF, FF, CR separate VTK ascii values).

## Behaviour worth knowing (recorded as it is)

- **Stored results with NaN or infinity cannot be paged.** They are written as `null` and reading them back fails
  (`pages_error.txt`): a `.frd` block that skips nodes, a step that lacks a field, a NaN in a CSV. The card then has no
  data. This is a bug in the Rust code.
- **Deeply nested XML crashes the process** (stack overflow, abort; checked by hand with 200000 open tags in `.vtu` and
  `.pvd`). No golden, because it cannot be recorded. This is a safety problem: the C code should limit the depth.
- A zlib block may declare any block size, and the output is not capped, so a compression bomb is unpacked (read from
  the source, not tested).
- Inline zlib written as **one** base64 stream (header and blocks together) is refused unless the header length happens
  to fit whole base64 groups. VTK writes two groups. So most `lie*_z_*_one` cases stop at that message.
- Entity references inside DataArray text (`&#52;`) are dropped.
- A CSV header's separator is the most frequent of `,` `;` tab, ties going to the later one in that order.

## Not covered

Too large to store or generate quickly: more than 3,000,000 surface triangles, more than 2,000,000 STL triangles, and
step thinning forced by the 6,000,000-number budget (`convert.rs`: `budget = (MAX_NUMBERS - 3*vertices) /
max(1, vertices * (fields + 3 if deform))`, `keep = min(max(1, max_steps), max(1, budget))`; `math/pick_steps` covers
which steps are then picked).
