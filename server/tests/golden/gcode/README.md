# Goldens of `physical-gcode`

What the Rust crate `server/crates/physical-gcode` returns for a set of inputs: the reference for the C rewrite.

## Regenerate

```sh
cd server && cargo run --release -p physical-gcode --example golden
```

Other crates have examples called `golden` too, and all of them land on `target/release/examples/golden`. If someone
builds at the same time, `cargo run` can start another crate's generator: check that the last line counts cases,
thresholds and profiles, or run `target/release/examples/golden-<hash>` (the one whose `.d` file names `physical-gcode`).

The generator is in `server/crates/physical-gcode/examples/golden/`. Its output is deterministic; it rewrites
everything here except this file. It needs the Rust code, so these files are frozen once that is deleted.

## Files

| File | Holds |
|---|---|
| `cases.jsonl` | One case per line (JSON) |
| `inputs/` | Inputs over 700 bytes, byte for byte |
| `pages/` | Whole preview pages (JSON array) for the cube, the vase and the 500 KB file |
| `profiles.json` | The printer profiles the cases name (`PrinterProfile`; its `f32` fields are widened to double) |
| `materials.json` | The material table and constants (`materials::MATERIALS`) |
| `thresholds.jsonl` | Each numeric limit: the last value on one side, the first on the other, and the two case ids |

## Inputs

`input` is one of:

- `{"text": "..."}`: the bytes of this string.
- `{"hex": "..."}`: these bytes.
- `{"file": "inputs/..."}`: the file, byte for byte.
- `{"parts": [{"text"|"hex": ..., "repeat": n}, ...]}`: each part `n` times, in order.

The crate takes a `&str`. The server makes it with `String::from_utf8_lossy` (every invalid sequence becomes U+FFFD,
one per maximal valid prefix, as in the Unicode standard), and so does the generator. The `parse_bytes_*` cases check
this. STL input is bytes and is not converted.

## Case kinds

**`gcode`**: `id`, `input`, and:

- `profile` (a name in `profiles.json`), `material`: the arguments of `analyze`.
- `report`: the whole `GcodeReport` of `analyze`. `passed`: `report.passed()`; the failures are the checks with
  `ok: false`, in order. `measure(text, material)` is this report with `checks: []` (the generator asserts it for
  every case).
- `filament`: `filament_by_layer`. `shares` are its private shares as doubles (empty: none). `through` lists
  `[layer, total_layers or null, result or null]`, one per call of `through`.
- `preview`: `gcode_pages`. Either `pages` (the whole array, when small) or `digest`, one entry per page: `bytes` and
  `fnv1a64` (FNV-1a, 64 bit) of the page as compact JSON, and the number of `layers`. With `file` the pages are also
  in that file. `gcode_page(text, i)` is element `i`; `past_end_error` is the message for `i` = number of pages.

Some cases leave out `filament` and `preview` (very large inputs and pure temperature limits); the `page*` cases hold
only `preview`.

**`stl`**: `preview` (as above, with the number of `positions`) and `past_end_error`, or `error` (the message of
`stl_pages`).

**`lookup`**: `materials::lookup(name)`: the canonical name or null.

**`old_report`**: `stored` is a report as an older server wrote it; reading it must give `report`.

## Using it from a C test

1. Read a line, build the input bytes, call the C functions.
2. `report`: compare every field. Strings (check names, details, material) byte for byte. Numbers: parse both and
   compare as `float` (the report fields are `f32`; serde writes the shortest text that gives the same `float`).
   `null` means the value was infinite or NaN.
3. `filament.shares`: compare as doubles, exactly. `through` results as `float`.
4. `preview`: serialize each page as compact JSON and compare `bytes` and `fnv1a64`, or compare with `pages`.

`thresholds.jsonl` is a summary for reading; the two cases it names are what a test runs. Its values are the generator's
parameter: in some rows that is a difference (a Z step, a climb) and the number in the G-code is a sum with it.
"Accepted" means the side with the behaviour the `limit` text describes.

## What has to match exactly

Found while recording; each is covered by cases.

**Numbers**

- Compile with `-ffp-contract=off`. Limits are recorded to the last bit of a double, and a fused multiply-add moves
  them. Keep the order of operations of the Rust expressions (`cooled >= n * 0.9`, `nozzle * 0.85`, `f / 60`).
- Number words follow Rust's `f64::from_str`: a whole word, with `inf`, `infinity`, `nan` in any case (then dropped as
  not finite), `1e999` (infinite, dropped), no hex, no trailing characters. `strtod` alone accepts more.
- Profile values are `f32` widened to double: a 0.4 mm nozzle is 0.4000000059604645.
- `rem_euclid`, arcs sampled at 72 points per turn (not their true extremes), `round` half away from zero, saturating
  float-to-integer casts.
- `%.0f`, `%.1f`, `%.2f` match Rust's rounding in details, but Rust writes `NaN` and `inf`, C writes `nan` and `inf`.

**Text**

- Lines end at `\n` or `\r\n`; a lone `\r` does not end one. The analysis splits words and trims on Unicode
  `White_Space` (U+00A0, U+3000, ...). The preview splits words on ASCII space, `\t`, `\n`, `\f`, `\r` only (not
  `\v`), but trims lines and comments on Unicode `White_Space`; it also strips a BOM at the start of any line.
- `No temperature window is known for the material ...` quotes the name with Rust's `{:?}`: `\"`, `\\`, `\t`, `\n`,
  `\r`, `\0`, and `\u{..}` for characters Rust calls not printable (see the `unknown_name_*` cases).

**Preview JSON**

- Page breaks depend on the byte length of each layer's JSON, so numbers must be written as serde_json writes doubles:
  shortest round-trip, always with `.0` or an exponent (`1.0`, `1e-7`, `1e16`, `1e+300` as recorded in `preview_huge`),
  `null` for non-finite.
- Keys are in the order the code writes them (`kind`, `page`, `next_page`, ...), as in the server build.
