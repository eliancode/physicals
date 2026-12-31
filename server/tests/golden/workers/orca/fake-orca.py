"""Fake OrcaSlicer CLI for the goldens. Pass 1 (--assemble) reads the model and settings and writes project.3mf,
pass 2 (--slice) writes plate_1.gcode. A word in the model picks the behaviour.

If a directory `record` exists next to this script, each pass writes there what it was given.
If `preview-project.3mf` lies next to this script, the PREVIEW model uses it as the project.
"""
import os
import re
import shutil
import signal
import subprocess
import sys

args = sys.argv[1:]
here = os.path.dirname(os.path.abspath(__file__))
rec = os.path.join(here, "record")
recording = os.path.isdir(rec)
sys.stdout.reconfigure(newline="\n")
sys.stderr.reconfigure(newline="\n")


def after(option):
    found = [value for name, value in zip(args, args[1:]) if name == option]
    return found[-1] if found else ""


def read(path):
    with open(path, "rb") as f:
        return f.read()


def write(path, data):
    with open(path, "wb") as f:
        f.write(data if isinstance(data, bytes) else data.encode())


def fail(code, message=""):
    if message:
        print(message, file=sys.stderr)
    sys.exit(code)


outdir = after("--outputdir")
last = args[-1] if args else ""
slicing = "--slice" in args
if recording:
    n = 2 if slicing else 1
    write(f"{rec}/pass{n}.argv", "".join(a + "\n" for a in args))
    write(f"{rec}/pass{n}.cwd", os.getcwd().replace("\\", "/") + "\n")
    write(f"{rec}/pass{n}.env", os.environ.get("APPIMAGE_EXTRACT_AND_RUN", ""))
    names = [name + "/" * os.path.isdir(os.path.join(outdir, name)) for name in os.listdir(outdir)]
    write(f"{rec}/pass{n}.ls", "".join(name + "\n" for name in sorted(names)))

mode = os.path.join(outdir, "mode")
model = read(mode if slicing else last)


def has(word):
    return re.search(rb"(?<!\w)" + word.encode() + rb"(?!\w)", model) is not None


def result(text):
    write(os.path.join(outdir, "result.json"), text + "\n")


def assemble():
    if recording:
        for name in ("machine.json", "process.json", "filament.json"):
            shutil.copyfile(os.path.join(outdir, name), os.path.join(rec, name))
    write(mode, model)
    if has("FAIL"):
        fail(3, "bad model")
    if has("SIGNAL"):
        os.kill(os.getpid(), signal.SIGKILL)
    if has("SILENT"):
        fail(1)
    if has("STDOUTONLY"):
        print("only on stdout")
        fail(2)
    if has("ERRORSTRING"):
        result('{"error_string":"The part is outside the plate","warnings":[]}')
        fail(1, "noise")
    if has("BADJSON"):
        result("not json")
        fail(1, "boom")
    if has("EMPTYERROR"):
        result('{"error_string":""}')
        fail(4, "\n".join(f"err {i}\n   " for i in range(1, 51)))
    if has("HANG"):
        child = subprocess.Popen([sys.executable, "-IS", "-c", "import time; time.sleep(30)"])
        if recording:
            write(f"{rec}/sleep.pid", f"{child.pid}\n")
        child.wait()
    if has("WARNFIRST"):
        result('{"warnings":[{"text":"floating region seen in pass 1"}]}')
    machine, process = after("--load-settings").split(";")
    filaments = after("--load-filaments")
    if has("PREVIEW"):
        shutil.copyfile(os.path.join(here, "preview-project.3mf"), os.path.join(outdir, "project.3mf"))
    else:
        settings = [read(os.path.join(outdir, name)) for name in (machine, process, filaments.split(";")[0])]
        write(os.path.join(outdir, "project.3mf"), model + f"\n; filaments={filaments}\n".encode() + b"".join(settings))
    if has("LONG"):
        for i in range(1, 31):
            print(f"out {i}\n")
            print(f"err {i}", file=sys.stderr)
    print("assembled")


def slice_project():
    gcode = os.path.join(outdir, "plate_1.gcode")
    if has("FAILSLICE"):
        fail(5, "slicing went wrong")
    if has("NOGCODE"):
        print("nothing to do")
        return
    if has("STABILITY"):
        result('{"error_string":"","warnings":[{"text":"Some objects are floating"}]}')
    if has("CANTILEVER"):
        result('{"warnings":[{"text":"Long CANTILEVER detected"},{"text":"Plate is crowded"},{"other":1},'
               '{"text":"Floating regions"}]}')
    if has("WARN"):
        result('{"error_string":"ignored on success","warnings":[{"text":"Plate is crowded"},{"text":7},'
               '{"text":"Seam is visible"}]}')
    if has("PREVIEW"):
        write(gcode, "; HEADER_BLOCK_START\n; HEADER_BLOCK_END\nG28\n")
    else:
        write(gcode, b"; fake orca gcode\n" + read(os.path.join(outdir, "project.3mf")))
    print("sliced")


slice_project() if slicing else assemble()
