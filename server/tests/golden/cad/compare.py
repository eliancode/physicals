#!/usr/bin/env python3
"""Run a CAD worker over the golden corpus and report where it differs from the recorded Python worker.

    python3 compare.py [--only build,inspect,look,compare,clashes] [--case GLOB] [--jobs N] [-v] WORKER_COMMAND...

    python3 compare.py ~/.local/share/physical-tools/workers/cad/.venv/bin/python ../../../workers/cad/cad_build.py
    python3 compare.py --parts ../../../build/release/physical-cad

With --parts the build runs take their sources from parts/ (the recorded ones ported to C), not from the case, and
parts/expect.json says where the C program's answer has to differ. parts/README.md says more.

The command gets the worker's arguments appended. Standard library only. Exit code 0: no differences.
The tolerances are the constants and rules below; README.md says why each is what it is.
"""

import argparse
import fnmatch
import gzip
import hashlib
import json
import math
import os
import re
import struct
import subprocess
import sys
import sysconfig
import tempfile
import zlib
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

HERE = Path(__file__).resolve().parent
PARTS = HERE / "parts"
# The two examples agents are shown are their own cases' sources.
EXAMPLES = {
    "example_bracket": HERE.parents[2] / "examples/bracket.c",
    "example_hinged_box": HERE.parents[2] / "examples/hinged_box.c",
}

# A picture passes when it has the same size and at most PIXEL_SHARE of its pixels differ by more than PIXEL_DIFF
# (0..255) in any channel.
PIXEL_DIFF = 48
PIXEL_SHARE = 0.005

# (absolute, relative) by JSON key: a number passes when it is within either.
NUMBERS = {
    "volume_mm3": (0.011, 1e-5),
    "area_mm2": (0.11, 1e-5),
    "solid_mass_pla_g": (0.011, 1e-5),
    "mm3": (0.11, 1e-4),
    "overlap_mm3": (0.011, 1e-4),
    "bed_contact_mm2": (0.11, 1e-4),
    "triangles": (4, 0.05),
    "min": (0.011, 0),
    "max": (0.011, 0),
    "size": (0.011, 0),
    "at": (0.011, 0),
    "gap_mm": (0.0021, 0),
    "nearest_mm": (0.0021, 0),
    "from": (0.0011, 0),
    "mm": (0.0021, 0),
    "place": (2e-6, 0),
    "frames": (2e-6, 0),
}
DEFAULT_NUMBER = (1e-9, 1e-9)
# Numbers inside texts (hole lines, face names, warnings, clash lines) are rounded to 2 decimals or fewer.
TEXT_NUMBER = (0.011, 1e-5)
# Lists whose order rests on sizes that can tie: matched in any order.
UNORDERED = {"overhangs", "solids", "material_added", "material_removed", "overlaps_at", "gaps", "at_rest"}
NUMBER_RE = re.compile(r"-?\d+(?:\.\d+)?(?:e-?\d+)?")


def close(a, b, rule):
    absolute, relative = rule
    return abs(a - b) <= max(absolute, relative * max(abs(a), abs(b)))


def same_text(a, b, rule=TEXT_NUMBER):
    if a == b:
        return True
    if NUMBER_RE.sub("#", a) != NUMBER_RE.sub("#", b):
        return False
    return all(close(float(x), float(y), rule) for x, y in zip(NUMBER_RE.findall(a), NUMBER_RE.findall(b)))


def diff(want, got, path="", key=""):
    """The differences between two JSON values, as lines. {"re": pattern} in `want` matches a whole string."""
    if isinstance(want, dict) and set(want) == {"re"}:
        if isinstance(got, str) and re.fullmatch(want["re"], got, re.S):
            return []
        return [f"{path}: {short(got)} does not match {short(want['re'])}"]
    number = lambda v: isinstance(v, (int, float)) and not isinstance(v, bool)  # noqa: E731
    if number(want) and number(got):
        if key == "size" and path.startswith(".sizes"):
            key = ""
        return [] if close(want, got, NUMBERS.get(key, DEFAULT_NUMBER)) else [f"{path}: {want} != {got}"]
    if type(want) is not type(got):
        return [f"{path}: {short(want)} != {short(got)}"]
    if isinstance(want, dict):
        out = []
        for k in sorted(set(want) | set(got)):
            if k not in want or k not in got:
                out.append(f"{path}.{k}: {'missing' if k not in got else 'not expected'}")
            elif k == "traceback_tail" and isinstance(want[k], str):
                # Python's own frames differ between installations; the line that says what went wrong does not.
                last = lambda t: t.splitlines()[-1] if t else ""  # noqa: E731
                if not same_text(last(want[k]), last(got[k])):
                    out.append(f"{path}.{k}: {last(want[k])!r} != {last(got[k])!r}")
            elif k == "output":
                if want[k] != got[k]:
                    out.append(f"{path}.{k}: {short(want[k])} != {short(got[k])}")
            elif k == "thinnest_walls":
                out += walls_diff(want[k], got[k], f"{path}.{k}")
            else:
                out += diff(want[k], got[k], f"{path}.{k}", k)
        return out
    if isinstance(want, list):
        if len(want) != len(got):
            return [f"{path}: {len(want)} entries != {len(got)}: {short(want)} / {short(got)}"]
        if key in UNORDERED:
            left, out = list(got), []
            for i, w in enumerate(want):
                match = next((j for j, g in enumerate(left) if not diff(w, g, "", key)), None)
                if match is None:
                    out.append(f"{path}[{i}]: nothing matches {short(w)}")
                else:
                    left.pop(match)
            return out
        return [line for i, (w, g) in enumerate(zip(want, got)) for line in diff(w, g, f"{path}[{i}]", key)]
    if isinstance(want, str):
        if want.startswith("walls a "):
            # Which of two equally thin places is named can differ; the thicknesses cannot.
            thick = lambda t: re.findall(r"(?:: |; )([\d.]+) mm at", t)  # noqa: E731
            return [] if got.startswith("walls a ") and thick(want) == thick(got) else [f"{path}: {want!r} != {got!r}"]
        return [] if same_text(want, got) else [f"{path}: {short(want)} != {short(got)}"]
    return [] if want == got else [f"{path}: {want} != {got}"]


def walls_diff(want, got, path):
    """Thicknesses in order; a place is compared only where no other listed wall is as thick."""
    if len(want) != len(got):
        return [f"{path}: {len(want)} walls != {len(got)}"]
    out = []
    for i, (w, g) in enumerate(zip(want, got)):
        if not close(w["mm"], g["mm"], NUMBERS["mm"]):
            out.append(f"{path}[{i}].mm: {w['mm']} != {g['mm']}")
        elif sum(close(w["mm"], o["mm"], NUMBERS["mm"]) for o in want) == 1 and w["mm"] != want[-1]["mm"]:
            out += diff(w["at"], g["at"], f"{path}[{i}].at", "at")
    return out


def short(value):
    text = json.dumps(value, ensure_ascii=False)
    return text if len(text) <= 160 else text[:157] + "..."


# ---- files -----------------------------------------------------------------------------------------------------------


def read_png(path):
    """(width, height, rows of RGB bytes) of an 8-bit or palette PNG without interlace."""
    data = Path(path).read_bytes()
    assert data[:8] == b"\x89PNG\r\n\x1a\n", f"{path} is not a PNG"
    at, chunks, palette = 8, [], None
    while at < len(data):
        (length,), kind = struct.unpack_from(">I", data, at), data[at + 4 : at + 8]
        body = data[at + 8 : at + 8 + length]
        if kind == b"IHDR":
            w, h, depth, colour, _, _, interlace = struct.unpack(">IIBBBBB", body)
        elif kind == b"PLTE":
            palette = body
        elif kind == b"IDAT":
            chunks.append(body)
        at += 12 + length
    assert not interlace and (depth == 8 or colour == 3), f"{path}: unsupported PNG"
    channels = {0: 1, 2: 3, 3: 1, 4: 2, 6: 4}[colour]
    stride, step = (w * channels * depth + 7) // 8, max(1, channels * depth // 8)
    raw, previous, rows = zlib.decompress(b"".join(chunks)), bytearray(stride), []
    for y in range(h):
        kind = raw[y * (stride + 1)]
        line = bytearray(raw[y * (stride + 1) + 1 : (y + 1) * (stride + 1)])
        if kind == 1:
            for i in range(step, stride):
                line[i] = (line[i] + line[i - step]) & 255
        elif kind == 2:
            line = bytearray((a + b) & 255 for a, b in zip(line, previous))
        elif kind == 3:
            for i in range(stride):
                line[i] = (line[i] + ((line[i - step] if i >= step else 0) + previous[i]) // 2) & 255
        elif kind == 4:
            for i in range(stride):
                a, b = (line[i - step] if i >= step else 0), previous[i]
                c = previous[i - step] if i >= step else 0
                pa, pb, pc = abs(b - c), abs(a - c), abs(a + b - 2 * c)
                line[i] = (line[i] + (a if pa <= pb and pa <= pc else b if pb <= pc else c)) & 255
        previous = line
        if colour == 3:
            if depth < 8:
                per, mask = 8 // depth, (1 << depth) - 1
                index = [(line[x // per] >> (8 - depth * (x % per + 1))) & mask for x in range(w)]
            else:
                index = line
            rows.append(b"".join(palette[3 * i : 3 * i + 3] for i in index))
        elif colour in (2, 6):
            rows.append(b"".join(bytes(line[i : i + 3]) for i in range(0, stride, channels)))
        else:
            rows.append(b"".join(bytes(line[i : i + 1]) * 3 for i in range(0, stride, channels)))
    return w, h, rows


def picture_share(want, got):
    """The share of pixels that differ by more than PIXEL_DIFF, or a text when the sizes differ."""
    a, b = read_png(want), read_png(got)
    if a[:2] != b[:2]:
        return f"size {a[0]}x{a[1]} != {b[0]}x{b[1]}"
    count = 0
    for p, q in zip(a[2], b[2]):
        if p != q:
            count += sum(
                max(abs(p[i] - q[i]), abs(p[i + 1] - q[i + 1]), abs(p[i + 2] - q[i + 2])) > PIXEL_DIFF
                for i in range(0, len(p), 3)
            )
    return count / (a[0] * a[1])


def stl_stats(path):
    """What a binary STL holds."""
    data = Path(path).read_bytes()
    (count,) = struct.unpack_from("<I", data, 80)
    assert len(data) == 84 + 50 * count, f"{path} is not a binary STL"
    lo, hi, volume, edges = [math.inf] * 3, [-math.inf] * 3, 0.0, {}
    for i in range(count):
        v = struct.unpack_from("<9f", data, 96 + 50 * i)
        a, b, c = v[0:3], v[3:6], v[6:9]
        volume += (
            a[0] * (b[1] * c[2] - b[2] * c[1]) + a[1] * (b[2] * c[0] - b[0] * c[2]) + a[2] * (b[0] * c[1] - b[1] * c[0])
        ) / 6
        for p in (a, b, c):
            for k in range(3):
                lo[k], hi[k] = min(lo[k], p[k]), max(hi[k], p[k])
        keys = [tuple(round(x, 5) for x in p) for p in (a, b, c)]
        for u, w in zip(keys, keys[1:] + keys[:1]):
            if u != w:
                edge = (u, w) if u < w else (w, u)
                edges[edge] = edges.get(edge, 0) + 1
    return {
        "triangles": count,
        "min": [round(x, 4) for x in lo],
        "max": [round(x, 4) for x in hi],
        "volume_mm3": round(volume, 3),
        "watertight": bool(edges) and all(n == 2 for n in edges.values()),
        "sha256": hashlib.sha256(data).hexdigest(),
    }


def stl_diff(want, got, name):
    out = []
    if not close(want["triangles"], got["triangles"], NUMBERS["triangles"]):
        out.append(f"{name}: {want['triangles']} triangles != {got['triangles']}")
    for k in ("min", "max"):
        out += diff(want[k], got[k], f"{name}.{k}", k)
    # A mesh within 0.01 mm of the surface: two meshers agree on the volume to a few parts in a thousand.
    if not close(want["volume_mm3"], got["volume_mm3"], (0.5, 0.003)):
        out.append(f"{name}: volume {want['volume_mm3']} != {got['volume_mm3']}")
    if want["watertight"] != got["watertight"]:
        out.append(f"{name}: watertight {want['watertight']} != {got['watertight']}")
    return out


def write_gz(path, data):
    path.write_bytes(gzip.compress(data, 9, mtime=0))


def mesh_numbers(kind):
    p, t, e = kind["positions"], kind["triangles"], kind["edges"]
    area = volume = 0.0
    for i in range(0, len(t), 3):
        a, b, c = (p[3 * j : 3 * j + 3] for j in t[i : i + 3])
        u, v = [b[k] - a[k] for k in range(3)], [c[k] - a[k] for k in range(3)]
        n = (u[1] * v[2] - u[2] * v[1], u[2] * v[0] - u[0] * v[2], u[0] * v[1] - u[1] * v[0])
        area += math.hypot(*n) / 2
        volume += sum(a[k] * n[k] for k in range(3)) / 6
    axes = [p[k::3] for k in range(3)]
    return {
        "triangles": len(t) // 3,
        "min": [min(x) for x in axes],
        "max": [max(x) for x in axes],
        "area": area,
        "volume": volume,
        "edges": sum(math.dist(e[i : i + 3], e[i + 3 : i + 6]) for i in range(0, len(e), 6)),
    }


def design_diff(want, got):
    out = []
    mesh_keys = ("positions", "triangles", "faces", "edges")
    plain = lambda d: {**d, "kinds": [{k: v for k, v in x.items() if k not in mesh_keys} for x in d["kinds"]]}  # noqa
    out += diff(plain(want), plain(got), "design")
    for i, (a, b) in enumerate(zip(want["kinds"], got["kinds"])):
        x, y, name = mesh_numbers(a), mesh_numbers(b), f"design.kinds[{i}]"
        if len(a["faces"]) != len(b["faces"]):
            out.append(f"{name}: {len(a['faces'])} faces != {len(b['faces'])}")
        if not close(x["triangles"], y["triangles"], (8, 0.15)):
            out.append(f"{name}: {x['triangles']} triangles != {y['triangles']}")
        for k in ("min", "max"):
            out += diff(x[k], y[k], f"{name}.{k}", k)
        for k, rule in (("area", (0.5, 0.01)), ("volume", (0.5, 0.02)), ("edges", (0.5, 0.01))):
            if not close(x[k], y[k], rule):
                out.append(f"{name}: mesh {k} {x[k]:.3f} != {y[k]:.3f}")
    return out


def step_names(path):
    return sorted(re.findall(r"\bPRODUCT\('((?:[^']|'')*)'", Path(path).read_text(errors="replace")))


# ---- running ---------------------------------------------------------------------------------------------------------


def places(work, case_dir, corpus, command):
    found = [(str(work), "{WORK}"), (str(case_dir), "{CASE}"), (str(corpus), "{CORPUS}")]
    found += [(sysconfig.get_path("stdlib"), "{PYLIB}")]
    found += [(str(Path(a).resolve().parent), "{WORKER}") for a in command if a.endswith(".py")]
    return sorted(found, key=lambda x: -len(x[0]))


def normalise(value, found):
    if isinstance(value, str):
        for real, name in found:
            value = value.replace(real, name)
        value = re.sub(r'/[^\s"]*?/site-packages', "{SITE}", value)
        return re.sub(r'/[^\s"]*?/lib/python3\.\d+(?=/)', "{PYLIB}", value)
    if isinstance(value, dict):
        return {k: normalise(v, found) for k, v in value.items()}
    if isinstance(value, list):
        return [normalise(v, found) for v in value]
    return value


def invoke(command, argv, env=None):
    proc = subprocess.run([*command, *argv], capture_output=True, text=True, errors="replace", timeout=600, env=env)
    lines = [x for x in proc.stdout.splitlines() if x.strip()]
    try:
        answer = json.loads(lines[-1])
    except (IndexError, ValueError):
        answer = None
    return proc, answer


def run_case(command, case_dir, todo, corpus, tmp, env=None):
    """Make the case's runs in order; yields (run, work folder, exit code, normalised answer, process)."""
    case_dir, corpus, tmp = Path(case_dir).resolve(), Path(corpus).resolve(), Path(tmp).resolve()

    def fill(text, work):
        return text.replace("{WORK}", str(work)).replace("{CASE}", str(case_dir)).replace("{CORPUS}", str(corpus))

    def prepare(work, files):
        for name, text in files.items():
            (work / name).parent.mkdir(parents=True, exist_ok=True)
            (work / name).write_text(text, encoding="utf-8")

    main = tmp / "work"
    prepare(main, todo["files"])
    for run in todo["runs"]:
        work = main
        if run.get("fresh"):
            work = tmp / run["id"]
            prepare(work, todo["files"])
        prepare(work, run.get("write", {}))
        proc, answer = invoke(command, [fill(a, work) for a in run["argv"]], env)
        if answer is not None:
            answer = normalise(answer, places(work, case_dir, corpus, command))
            if run["argv"][0] == "--source" and (work / "out").is_dir():
                answer["files"] = sorted(str(p.relative_to(work / "out")) for p in (work / "out").rglob("*"))
        yield run, work, proc.returncode, answer, proc


def c_source(case, run_id):
    """The C source of a build run of this case, or None when it has no counterpart."""
    if run_id.startswith("before"):
        files = [PARTS / case / f"{run_id}.c"]
    else:
        files = [EXAMPLES.get(case), PARTS / f"{case}.c", PARTS / case / "part.c"]
    return next((f for f in files if f and f.is_file()), None)


def ported(case, todo):
    """The case with its Python sources replaced by the ones in C, or without its build runs when there are none."""
    headers = [*PARTS.glob("*.h"), *(PARTS / case).glob("*.h")]
    files = {k: v for k, v in todo["files"].items() if not k.endswith(".py")}
    files.update({f"src/{h.name}": h.read_text(encoding="utf-8") for h in headers})
    runs, left_out = [], False
    for run in todo["runs"]:
        if run["argv"][0] != "--source":
            runs.append(run)
            continue
        write = dict(run.get("write", {}))
        source = c_source(case, run["id"])
        if write:
            if source is None:
                left_out = True
                continue
            name = next(iter(write))
            write = {name.removesuffix(".py") + ".c" if name.endswith(".py") else name: source.read_text("utf-8")}
        argv = list(run["argv"])
        argv[1] = argv[1].removesuffix(".py") + ".c" if argv[1].endswith(".py") else argv[1]
        runs.append({**run, "write": write, "argv": argv})
    return {"files": files, "runs": runs}, left_out


def differences(case):
    """What parts/expect.json says about a case."""
    file = PARTS / "expect.json"
    return json.loads(file.read_text(encoding="utf-8")).get(case, {}) if file.is_file() else {}


def overridden(expected, override):
    """A recorded run with the keys of `override` in place of the answer's; null removes one. A failure in place of a
    success replaces the answer as a whole."""
    fails = override.get("ok") is False and expected["answer"].get("ok")
    answer = {**({} if fails else expected["answer"]), **{k: v for k, v in override.items() if k != "exit"}}
    return {"exit": override.get("exit", expected["exit"]), "answer": {k: v for k, v in answer.items() if v is not None}}


def kind_of(run_id):
    kind = run_id.rstrip("0123456789").split("_")[0]
    return "build" if kind == "before" else kind


def check_case(command, case_dir, corpus, only, parts=False):
    """(problems, runs checked, worst picture share, whether the case has no C source)."""
    todo = json.loads((case_dir / "case.json").read_text())
    left_out, differs = False, {}
    if parts:
        todo, left_out = ported(case_dir.name, todo)
        differs = differences(case_dir.name)
    runs = [r for r in todo["runs"] if kind_of(r["id"]) in only]
    problems, checked, worst = [], 0, 0.0
    with tempfile.TemporaryDirectory() as tmp:
        for run, work, code, answer, proc in run_case(command, case_dir, {**todo, "runs": runs}, corpus, Path(tmp)):
            name = run["id"]
            if name.startswith("before"):
                continue
            checked += 1
            expected = json.loads((case_dir / f"{name}.json").read_text())
            override = differs.get(name, differs.get("build") if name == "build_plain" else None)
            if override:
                expected = overridden(expected, override)
            if answer is None:
                problems.append(f"{name}: no JSON on the last stdout line (exit {code}): {proc.stderr[-500:]}")
                continue
            if len([x for x in proc.stdout.splitlines() if x.strip()]) != 1:
                problems.append(f"{name}: more than one line on stdout")
            if code != expected["exit"]:
                problems.append(f"{name}: exit {code} != {expected['exit']}")
            want = expected["answer"]
            if "image" in want and "image" in answer:
                shot = Path(tmp) / f"{name}.png"
                import base64

                shot.write_bytes(base64.b64decode(answer["image"]["data"]))
                share = picture_share(case_dir / want["image"]["png"], shot)
                if isinstance(share, str):
                    problems.append(f"{name}: picture {share}")
                else:
                    worst = max(worst, share)
                    if share > PIXEL_SHARE:
                        problems.append(f"{name}: {share:.2%} of the picture's pixels differ")
                answer = {**answer, "image": {**want["image"]}} if "data" in answer["image"] else answer
            problems += [f"{name}{line}" for line in diff(want, answer)]
            if name == "build" and answer.get("ok") and (case_dir / "model").is_dir():
                if differs.get("build", {}).get("ok") is not False:
                    names = given_names if parts else step_names
                    problems += check_outputs(command, case_dir, corpus, work, differs, names)
    return problems, checked, worst, left_out


# What a STEP writer calls a product nobody named: by the kind of shape, numbered below a named group, or a reference's
# entry. Which one it is depends on the classes build123d wraps a shape in, which C does not have.
UNNAMED = re.compile(r"(COMPOUND|SOLID)(-\d+)?")


def given_names(path):
    """step_names() with every default name the same, so that only the labels and the number of products count."""
    return sorted("(unnamed)" if UNNAMED.fullmatch(n) else n for n in step_names(path) if not n.startswith("=>["))


def check_outputs(command, case_dir, corpus, work, differs, names):
    """The files a build wrote: the STLs, the STEP and the design card's data."""
    out, model = [], case_dir / "model"
    for name, want in json.loads((model / "stl.json").read_text()).items():
        want = {**want, **differs.get("stl", {}).get(name, {})}
        path = work / "out" / name
        if not path.is_file():
            out.append(f"build: {name} was not written")
        else:
            out += stl_diff(want, stl_stats(path), f"build {name}")
    for golden in model.glob("*.step"):
        made = work / "out" / golden.name
        if not made.is_file():
            out.append(f"build: {golden.name} was not written")
            continue
        if names(golden) != names(made):
            out.append(f"build STEP product names: {names(golden)} != {names(made)}")
        inspected = case_dir / "inspect0.json"
        todo = json.loads((case_dir / "case.json").read_text())
        plain = any(r["id"] == "inspect0" and len(r["argv"]) == 3 for r in todo["runs"])
        if plain and inspected.is_file():
            # The candidate's own STEP has to read back as the golden one does.
            _, answer = invoke(command, ["inspect", "--file", str(made)])
            if answer is None:
                out.append("build: inspect of the written STEP gave no answer")
            else:
                answer = normalise(answer, places(work, case_dir, corpus, command))
                want = {**json.loads(inspected.read_text())["answer"], **differs.get("read_back", {})}
                out += [f"build STEP read back{line}" for line in diff(want, answer)]
    if (model / "design.json.gz").is_file():
        made = work / "design.json"
        if not made.is_file():
            out.append("build: no design JSON was written")
        else:
            want = json.loads(gzip.decompress((model / "design.json.gz").read_bytes()))
            for key, value in differs.get("design", {}).items():
                if key == "kinds":  # fields of single kinds, by name
                    theirs = {k["name"]: k for k in json.loads(made.read_text())["kinds"]}
                    for kind in want["kinds"]:
                        changed = dict(value.get(kind["name"], {}))
                        if changed.get("face_names") == "any order":  # the same faces, listed as drawn in another order
                            ours = theirs.get(kind["name"], {}).get("face_names", [])
                            same = sorted(ours) == sorted(kind["face_names"])
                            changed["face_names"] = ours if same else kind["face_names"]
                        if up := changed.pop("raised", 0):  # the kind's own origin lies this much lower than recorded
                            for key_ in ("positions", "edges"):
                                kind[key_] = [v + up if i % 3 == 2 else v for i, v in enumerate(kind[key_])]
                        kind.update(changed)
                else:
                    want[key] = value
            out += [f"build {line}" for line in design_diff(want, json.loads(made.read_text()))]
    return out


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--only", default="build,inspect,look,compare,clashes", help="which commands to check")
    p.add_argument("--case", default="*", help="glob over case names")
    p.add_argument("--jobs", type=int, default=max(1, (os.cpu_count() or 2) // 2))
    p.add_argument("-v", "--verbose", action="store_true")
    p.add_argument("--parts", action="store_true", help="build the C sources in parts/ instead of the Python ones")
    p.add_argument("command", nargs=argparse.REMAINDER)
    args = p.parse_args()
    if not args.command:
        p.error("give the worker command")
    command = [str(Path(a).resolve()) if Path(a).exists() and a.endswith(".py") else a for a in args.command]
    command[0] = os.path.abspath(command[0]) if os.path.sep in command[0] else command[0]
    os.environ["PYTHONDONTWRITEBYTECODE"] = "1"
    corpus = HERE / "cases"
    cases = sorted(d for d in corpus.iterdir() if d.is_dir() and fnmatch.fnmatch(d.name, args.case))
    only = set(args.only.split(","))
    total = bad = 0
    worst = (0.0, "")
    missing = []
    with ThreadPoolExecutor(args.jobs) as pool:
        futures = [(d, pool.submit(check_case, command, d, corpus, only, args.parts)) for d in cases]
        for case_dir, future in futures:
            try:
                problems, checked, share, left_out = future.result()
            except Exception as exc:
                problems, checked, share, left_out = [f"{type(exc).__name__}: {exc}"], 0, 0.0, False
            if left_out and "build" in only:
                missing.append(case_dir.name)
            total += checked
            worst = max(worst, (share, case_dir.name))
            if problems:
                bad += 1
                print(f"DIFF {case_dir.name}")
                for line in problems[:None if args.verbose else 8]:
                    print(f"  {line}")
    if missing:
        print(f"not built, no counterpart in C: {', '.join(missing)}")
    print(f"{len(cases)} cases, {total} runs: {bad} cases differ; largest picture difference {worst[0]:.4%} {worst[1]}")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
