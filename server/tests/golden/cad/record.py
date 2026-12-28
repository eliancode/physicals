"""Record the goldens from the Python worker.

    ~/.local/share/physical-tools/workers/cad/.venv/bin/python record.py [--out DIR] [case ...]

Writes DIR/cases/<name>/ (default: beside this file). The venv is only read.
"""

import argparse
import base64
import json
import os
import shutil
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

sys.dont_write_bytecode = True
HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import compare as C  # noqa: E402
import corpus  # noqa: E402

WORKER = corpus.REPO / "server/workers/cad/cad_build.py"
ENV = {**os.environ, "PYTHONDONTWRITEBYTECODE": "1"}


def plan(name, spec):
    """case.json: the files to create in the work folder, and the runs in order."""
    file = spec.get("file", "part.py")
    files = {f"src/{k}": v for k, v in spec.get("modules", {}).items()}
    files.update(spec.get("files", {}))
    runs = []
    for i, source in enumerate(spec.get("before", [])):
        runs.append({"id": f"before{i}", "write": {f"src/{file}": source},
                     "argv": ["--source", f"{{WORK}}/src/{file}", "--out-dir", "{WORK}/out"]})
    argv = ["--source", f"{{WORK}}/src/{file}", "--out-dir", "{WORK}/out"]
    if spec.get("views"):
        argv += ["--views", spec["views"]]
    if spec.get("design"):
        argv += ["--design", "{WORK}/design.json"]
    argv += spec.get("args", [])
    write = {f"src/{file}": spec["source"]} if "source" in spec else {}
    runs.append({"id": "build", "write": write, "argv": argv})
    if spec.get("views") or spec.get("design"):
        # The same without pictures and card: what the report holds then.
        runs.append({"id": "build_plain", "write": write, "fresh": True,
                     "argv": ["--source", f"{{WORK}}/src/{file}", "--out-dir", "{WORK}/out"]})
    args_ = spec.get("args", [])
    stem = args_[args_.index("--name") + 1] if "--name" in args_ else Path(file).stem
    step = f"{{CASE}}/model/{stem}.step"
    inspect = spec.get("inspect", True)
    if inspect:
        for i, extra in enumerate([[]] if inspect is True else inspect):
            runs.append({"id": f"inspect{i}", "argv": ["inspect", "--file", step, *extra]})
    for i, extra in enumerate(spec.get("look", [])):
        runs.append({"id": f"look{i}", "argv": ["look", "--file", step, *extra]})
    for old, new in spec.get("compare", []):
        runs.append({"id": f"compare_{old}_{new}", "argv": [
            "compare", "--old", corpus.step_of(old), "--new", corpus.step_of(new)]})
    return {"files": files, "runs": runs}


def write_answer(case_dir, run_id, code, answer):
    image = answer.get("image")
    if image:
        (case_dir / f"{run_id}.png").write_bytes(base64.b64decode(image["data"]))
        answer = {**answer, "image": {"mime_type": image["mime_type"], "png": f"{run_id}.png"}}
    text = json.dumps({"exit": code, "answer": answer}, indent=1, ensure_ascii=False)
    (case_dir / f"{run_id}.json").write_text(text + "\n")


def record(name, spec, out):
    case_dir = out / "cases" / name
    shutil.rmtree(case_dir, ignore_errors=True)
    case_dir.mkdir(parents=True)
    todo = plan(name, spec)
    (case_dir / "case.json").write_text(json.dumps(todo, indent=1, ensure_ascii=False) + "\n")
    worker = [sys.executable, str(WORKER)]
    with tempfile.TemporaryDirectory() as tmp:
        for run, work, code, answer, proc in C.run_case(worker, case_dir, todo, out / "cases", Path(tmp), ENV):
            if answer is None:
                raise RuntimeError(f"{name}/{run['id']}: no answer: {proc.stderr[-2000:]}")
            lines = [x for x in proc.stdout.splitlines() if x.strip()]
            if len(lines) != 1:
                print(f"{name}/{run['id']}: {len(lines)} lines on stdout")
            if run["id"].startswith("before"):
                assert code == 0, (name, answer)
                continue
            if run["id"] == "build":
                keep_model(name, spec, case_dir, work, answer)
            write_answer(case_dir, run["id"], code, answer)
            if run["id"] == "build" and not (case_dir / "model").is_dir():
                drop_reads(case_dir, todo)


def drop_reads(case_dir, todo):
    """A build that made no STEP has nothing to inspect or look at."""
    todo["runs"][:] = [r for r in todo["runs"] if not any("{CASE}/model" in a for a in r["argv"])]
    (case_dir / "case.json").write_text(json.dumps(todo, indent=1, ensure_ascii=False) + "\n")


def keep_model(name, spec, case_dir, work, answer):
    """The STEP, the BREP of the shape, what the STLs hold and the design card's data."""
    if not answer.get("ok"):
        return
    model = case_dir / "model"
    model.mkdir()
    step = next(p for p in (work / "out").glob("*.step"))
    shutil.copy(step, model / step.name)
    stls = {str(p.relative_to(work / "out")): C.stl_stats(p) for p in sorted((work / "out").rglob("*.stl"))
            if p.stat().st_size}
    (model / "stl.json").write_text(json.dumps(stls, indent=1) + "\n")
    design = work / "design.json"
    if design.is_file():
        C.write_gz(model / "design.json.gz", design.read_bytes())
    source = work / "src" / spec.get("file", "part.py")
    run = subprocess.run([sys.executable, str(HERE / "dump.py"), str(WORKER.parent), str(source), str(model)],
                         capture_output=True, text=True, env=ENV, timeout=300)
    if run.returncode:
        raise RuntimeError(f"{name}: dump failed: {run.stderr[-2000:]}")


def record_clashes(name, out):
    """`clashes` run directly on the folder an assembly's build hands to its child."""
    case_dir = out / "cases" / name
    todo = json.loads((case_dir / "case.json").read_text())
    if not (case_dir / "model/clashes/job.json").is_file():
        return
    todo["runs"].append({"id": "clashes", "argv": ["clashes", "--folder", "{CASE}/model/clashes"]})
    (case_dir / "case.json").write_text(json.dumps(todo, indent=1, ensure_ascii=False) + "\n")
    with tempfile.TemporaryDirectory() as tmp:
        only = {"files": {}, "runs": todo["runs"][-1:]}
        for run, _, code, answer, _ in C.run_case([sys.executable, str(WORKER)], case_dir, only, out / "cases",
                                                  Path(tmp), ENV):
            write_answer(case_dir, run["id"], code, answer)


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--out", type=Path, default=HERE)
    p.add_argument("--jobs", type=int, default=6)
    p.add_argument("cases", nargs="*")
    args = p.parse_args()
    names = args.cases or list(corpus.CASES)
    out = args.out.resolve()
    needs = lambda n: "{CORPUS}" in json.dumps(plan(n, corpus.CASES[n]))  # noqa: E731
    with ThreadPoolExecutor(args.jobs) as pool:
        # First the builds, so every STEP another case reads exists.
        def first(name):
            spec = corpus.CASES[name]
            bare = {k: v for k, v in spec.items() if not (needs(name) and k in ("inspect", "look", "compare"))}
            record(name, bare, out)

        def second(name):
            if needs(name):
                record(name, corpus.CASES[name], out)
            record_clashes(name, out)

        for stage in (first, second):
            for name, future in [(n, pool.submit(stage, n)) for n in names]:
                try:
                    future.result()
                except Exception as exc:
                    print(f"FAILED {name}: {type(exc).__name__}: {exc}")
    print(f"recorded {len(names)} cases into {out}")


if __name__ == "__main__":
    main()
