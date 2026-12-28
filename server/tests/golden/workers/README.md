# Goldens: workers (`physical-workers`)

Recorded from the Rust code. Regenerate: `cd server && cargo run --release -p physical-workers --example golden`
(needs `sh`, `python3`; Linux). Output is the same every run. It uses `/tmp/physical-golden-workers` and sets HOME and
PATH only inside its own process. Sources: `crates/physical-workers/examples/golden/`; it compiles `presets.rs`,
`render.rs` and `thumbnail.rs` from the crate's own sources. No real OrcaSlicer is run.

JSON here is written as the server writes it: **object keys keep their insertion order** (the server build has
`serde_json/preserve_order`). Pretty = 2-space indent, `"key": value`, empty `{}`/`[]`, non-ASCII raw, `"` `\` and
control characters escaped (`\n`, `\u0001`), `/` not escaped.

## presets/

| File | Holds |
|---|---|
| `presets_list.json` | `Slicer::presets()` serialised |
| `families.json` | per family: what `build.rs` derives (model, bed, nozzle, extruders, bed type, materials, qualities) and SHA-256 of the three files written for a slice: `machine.json` (compact, the same for every request), `process.json` per quality and supports, `filament.json` per material |
| `full/<n>_<family>/` | the three files of five requests, exact bytes (`full.json` lists the requests) |
| `cases.json` | requests with overrides, odd spelling and every refusal: keys changed against the same request without overrides, hashes, `name`, or the error |

C test: build the plan from `server/presets/`, serialise, compare bytes (`full/`) and hashes (all the rest). A process
file does not depend on the material; a filament file depends only on family and material (without overrides).

## orca/

| File | Holds |
|---|---|
| `fake-orca.sh` | the stub CLI; a word in the model picks what it does |
| `preview-project.3mf` | the project the stub uses for the model `PREVIEW` (put it next to the script) |
| `cases.json` | one slice each: request, result or error text, `log`, `calls` (argv, cwd, env, work directory listing at each pass), `files` written, `work_dirs_left`, `grandchild_alive_after` |
| `files/<hash>.json` | the settings files the stub received, exact bytes |
| `find_binary.json` | where the binary is looked for: a file layout under a root, `configured`, `HOME`, `PATH`, the result |

C test: for each case copy the stub and `preview-project.3mf` into a fresh root, `mkdir root/record`, put the model
(`model_text`) in the blob store, slice, compare. `$ROOT` is that root, `$WORK` the slice's own directory
`<work_root>/slice-<pid>-<n>-<nanos>` (the config's work root is `$ROOT/work`).
`binary`: `fake` = the stub as `$ROOT/orca-slicer`; `missing` = a path that does not exist; `directory` = `$ROOT`;
`not_executable` = mode 644; `bad_interpreter` = `#!/nonexistent/sh`. `store`: `no_local_path` (lookup says
`not found: <sha>`), `wrong_local_path` (a path that does not exist), `put_fails` (`storage error: disk full`).
Unless `PREVIEW`, `result.ok.gcode.sha256` covers the stub's output, which contains the settings files.

The stub's usual `project.3mf` is not a zip, so those logs carry the warning "the G-code has no preview picture: ...
invalid Zip archive: Could not find EOCD". Text after `unreadable: ` comes from the Rust zip library: compare the part
before it. For `PREVIEW` the G-code contains PNG bytes, so only the picture sizes are recorded.

## thumbnail/

| File | Holds |
|---|---|
| `projects/*.3mf` | input projects (deflate zip, fixed timestamps) |
| `read.json` | per project: the triangles on the plate (9 f32 each: three corners) or the error |
| `embed.json` | machine preset text, G-code, project → error (G-code unchanged) or the new G-code with every picture's length and base64 replaced by `<LENGTH>` / `<DATA>`, plus SHA-256 of each picture's decoded RGBA |
| `example.gcode` | one complete output. Its PNG bytes and length depend on the Rust PNG encoder: compare decoded pixels |

Base64 is standard with padding, 78 characters per line, each prefixed `; `; the length is that of the base64 text.
Library detail follows `unreadable: `, `malformed: ` (XML errors only) and `the machine preset: `.

## render/

`meshes.json`: name → triangles (9 numbers, f32 written as f64; parse to float). `cases.json`: mesh, width, height,
`png` (RGBA 8 bit) and `rgba_sha256` of the raw pixels (row by row, 4 bytes per pixel). C test: draw, compare the hash;
on a mismatch decode the PNG and diff.

For the same pixels: all arithmetic in `float` in the order of `render.rs`, no FMA or fast-math (`-ffp-contract=off`),
float → byte casts truncate. The last step is the `image` crate's `resize(Triangle)` from 4x, without premultiplying
alpha: first vertically into a float RGBA picture, then horizontally with rounding (half away from zero) and clamping to
0..255. Per output index `o`, with `ratio = in/out` (here 4), `s = max(ratio, 1)`: `c = (o+0.5)*ratio`,
`left = clamp(floor(c - s), 0, in-1)`, `right = clamp(ceil(c + s), left+1, in)`, weight of input `i` in
`[left, right)` is `max(0, 1 - |(i - (c-0.5)) / s|)`, then each weight is divided by their sum (summed in order).

## pool/

`stub_worker.py`: the worker (run as `python3 <path>`; keep a copy outside the source tree, `$DIR` is its directory).
`scenarios.json`: per scenario the backoff config and steps with results.

Ops: `call` (worker, method, params, timeout_ms; `params_bytes` = a string of that many `x`; `min_ms` = it may not
return sooner, counted from the crash before it), `spawn`/`join` (a call in the background, started 150 ms before the
next step), `pid` (`running`, and whether it is the same process as last seen), `child_alive` (the grandchild whose
pid is in `$DIR/child.pid`: false means the process group was killed), `names`, `register` (same spec again), `drop`
(drop the pool). Workers: `stub`; `ghost` = `/nonexistent/physical-worker-binary`; `empty` = no command; `plain` =
the script itself, mode 644; `bad_cwd` = `python3` in `/nonexistent`.

Limits, as in `pool.rs`: the last 20 stderr lines go into a crash message, joined by ` | `; the wait before a restart
is `backoff_base * 2^(crashes_in_a_row - 1)`, at most `backoff_max`, less the time since the crash; a good reply resets
the count, an error reply does not; a kill after a timeout is not a crash. Orca's log and stderr error keep the last 40
non-blank lines per pass (stdout then stderr).

## Behaviour kept as it is

`find_binary` picks the last AppImage by byte order (`2.5` wins over `2.10`). A missing working directory is reported
as the program not being found. Warnings left in `result.json` by pass 1 count for pass 2 when pass 2 writes none.
A call in flight on a worker killed for another reason than its own says "killed after a call timed out".
