"""What the C server answers differently on purpose, for `replay.py --c`.

`apply` turns a recorded transcript into what the C server has to say, and replay.py compares as usual. So anything not
listed here still fails, and so does an entry that no longer changes anything. Agents write parts in C with `cad.h`
(docs/c-rewrite.md, decision of 2026-12-27); every difference below follows from that. In this mode the harness writes
`.c` parts, sets `[cad] program` to stubs/physical-cad, and calls the program beside the server `<BIN>/physical-cad`.
That one has to exist (it needs OpenCASCADE), because `doctor` looks for it.
"""
import fnmatch
import os
import re

import run

HERE = os.path.dirname(os.path.realpath(__file__))
SERVER = os.path.normpath(os.path.join(HERE, "../../.."))


def read(*path):
    with open(os.path.join(*path), encoding="utf-8") as f:
        return f.read()


# ---- what C says

CAD_BUILD = (
    'Build a 3D part, or a design of several parts, from a C file in your project. Use it after every change to '
    'the source. The file includes `cad.h` and has a function `Shape part(void)` that returns the finished '
    'shape; `cad_guide` lists the functions, so read it before you write your first part. Dimensions are in '
    'millimetres. On success the `.step` and `.stl` are written next to the source (named after the file, or '
    '`name` if given). Check the result against what you meant: `warnings`; `holes` and `cylinders` with their '
    'size, depth and position as built; and after an edit `change`, which says where material was added or '
    'removed since the last build and which holes went or came (`same_shape` means your edit did nothing). '
    '`output` is what the source printed, so `printf` the values you want to know, and `check` the dimensions '
    'the person gave you. Pass `views` to get a picture as well. The result also has the bounding box, volume, '
    'solid count, `valid` and `watertight` flags and an upper bound of the PLA mass. On failure the error names '
    'the line of your file: fix it and build again. A build is stopped after 180 seconds.\n'
    '\n'
    'SEVERAL PARTS: return a `group` of labelled, placed parts. You get `parts` (each with its own numbers and '
    '`stl`), `plate` (one `.stl` with every printed part side by side, so they are one print) and `clashes`: '
    'parts that overlap, at rest or during a `motion`. `design_sha256` is for `show_card`.'
)
CAD_SOURCE = ('Absolute path to the .c file of the part in your project, e.g. '
              '`/home/me/Repos/bracket/cad/bracket/bracket.c`.')
CAD_GUIDE_TOOL = {
    "annotations": {"readOnlyHint": True},
    "description": (
        'How to write a part for `cad_build`: a small example and every function of `cad.h`, one line each. Read '
        'it once in a thread, before you write or change a part. With `several_parts`, also a complete design of '
        'several parts that moves and has building steps. Returns plain text.'
    ),
    "inputSchema": {
        "additionalProperties": False, "type": "object",
        "properties": {"several_parts": {"type": "boolean",
                                         "description": "Also show a complete design of several parts."}},
    },
    "name": "cad_guide",
}
NOT_C = ("is not a .c file. Parts are written in C with `cad.h`: `cad_guide` shows how. (A build123d .py file has to be "
         "written again; its .step still works in the other tools.)")


def guide_text():
    """`cad_guide` without arguments: the comment at the top of cad.h."""
    lines = []
    for line in read(SERVER, "src/cad/cad.h").split("\n"):
        if not line.startswith("//"):
            break
        lines.append(line[2:].removeprefix(" ") + "\n")
    return "".join(lines)


def guide_call(step, arguments, text, error=False):
    """The whole entry of a `cad_guide` call, which the Rust server did not have."""
    result = {"content": [{"text": text, "type": "text"}], "isError": error}
    message = {"id": 1, "jsonrpc": "2.0", "method": "tools/call", "params": {"arguments": arguments, "name": "cad_guide"}}
    return {
        "step": step, "kind": "http",
        "request": {"method": "POST", "path": "/mcp", "headers": {"Content-Type": "application/json"},
                    "body": {"json": message}},
        "response": {"status": 200, "headers": {"connection": "close", "content-type": "application/json"},
                     "length_matches": True, "body": {"json": {"id": 1, "jsonrpc": "2.0", "result": result}}},
    }


# ---- kinds of change: each takes an entry and changes it


def strings(value, change):
    if isinstance(value, dict):
        return {k: strings(v, change) for k, v in value.items()}
    if isinstance(value, list):
        return [strings(v, change) for v in value]
    return change(value) if isinstance(value, str) else value


def says(old, new):
    return lambda entry: strings(entry, lambda s: s.replace(old, new))


def c_source(entry):
    """The parts of the project are `.c` files. (The stub's own made-up traceback still names part.py.)"""
    path = r"(<TMP>/project/(?:ro/)?(?:part|assembly|no_stl|lost_stl|error|bare_error|garbage|silent|exit1|no))\.py\b"
    return strings(entry, lambda s: re.sub(path, r"\1.c", "part.c" if s == "part.py" else s))


def doctor_cad(status, text):
    """`doctor`'s line about CAD, and its count of warnings."""
    line = f"   OK   cad            {text}" if status == "OK" else f"  WARN  cad            {text}"

    def change(s):
        old = re.search(r"(?m)^ +(OK|WARN) +cad +.*$", s)
        if not old:
            return s
        s = s[:old.start()] + line + s[old.end():]
        if old[1] == "WARN" and status == "OK":
            s = re.sub(r"(\d+) (warnings?)$", lambda m: f"{int(m[1]) - 1} warning{'' if int(m[1]) == 2 else 's'}", s,
                       flags=re.M)
        return s

    return lambda entry: strings(entry, change)


def tool_list(entry):
    tools = entry["response"]["body"]["json"]["result"]["tools"]
    at = next(i for i, t in enumerate(tools) if t["name"] == "cad_build")
    tools[at]["description"] = CAD_BUILD
    tools[at]["inputSchema"]["properties"]["source"]["description"] = CAD_SOURCE
    tools.insert(at + 1, CAD_GUIDE_TOOL)
    return entry


def one_more_name(entry):
    entry["names"].insert(entry["names"].index("cad_build") + 1, "cad_guide")
    entry["untested"].append("cad_guide")  # the scenario has no sample input, so it calls it with none
    return entry


def worker_args(entry):
    """`physical-cad build ...`, where `cad_build.py` took the arguments of a build without a command."""
    for line in entry["lines"]:
        if line[:1] == ["--source"]:
            line.insert(0, "build")
    return c_source(entry)


# ---- the list: (scenario, steps, change, reason)

PERMISSIONS = "permissions_*"
BRIEFING = says(read(HERE, "fixtures/rust_briefing.md"), read(SERVER, "briefing.md"))
BRIEFING_WHY = "the briefing says how to write parts in C (briefing.md)"
C_PARTS = "parts are .c files"
NO_PY = "`cad_build` refuses build123d sources"
PROGRAM = "`[cad] program` names physical-cad; `python` and `script` are read and ignored"

DIFFERENCES = [
    ("briefing", ["briefing", "briefing with summaries only"], BRIEFING, BRIEFING_WHY),
    ("mcp_lists_with_everything_on", ["briefing with summaries and photos"], BRIEFING, BRIEFING_WHY),
    (PERMISSIONS, ["physical_briefing"], BRIEFING, BRIEFING_WHY),
    ("tool_input_validation", ["physical_briefing: unknown field"], BRIEFING, BRIEFING_WHY),

    ("mcp_lists_with_everything_on", ["tools/list with summaries"], tool_list,
     "`cad_build` describes C sources, and there is `cad_guide`"),
    ("mcp_lists_and_resources", ["tools/list", "tools/list with a cursor"], tool_list,
     "`cad_build` describes C sources, and there is `cad_guide`"),
    ("mcp_lists_and_resources", ["tools/call unknown tool", "tools/call unknown tool with args"],
     says("cad_build, cad_inspect", "cad_build, cad_guide, cad_inspect"), "`cad_guide` is one of the tools"),
    (PERMISSIONS, ["tools"], one_more_name, "`cad_guide` is one of the tools"),

    (PERMISSIONS, ["cad_build"], c_source, C_PARTS),
    ("tool_input_validation", ["cad_build: name wrong type", "cad_build: views wrong item", "cad_build: views wrong type"],
     c_source, C_PARTS),
    ("tool_cad", ["build", "build with name and views", "build: assembly", "build: no_stl", "build: lost_stl",
                  "build: error", "build: bare_error", "build: garbage", "build: silent", "build: exit1",
                  "build: missing", "build: relative", "build: bad name", "build: long name", "build: five views",
                  "build in a read-only folder", "inspect: not step", "inspect: against not step"], c_source, C_PARTS),
    ("tool_cad", ["build: relative"], says("`part.py` is a relative path", "`part.c` is a relative path"), C_PARTS),
    ("tool_cad", ["build: not python"],
     says("is not a .py file. `cad_build` builds build123d Python sources only.", NOT_C), NO_PY),
    ("tool_cad", ["what the worker was run with"], worker_args, "physical-cad takes the command first"),

    ("tool_cad_broken_worker", ["no python"], c_source, C_PARTS),
    ("tool_cad_broken_worker", ["no python", "no python, inspect"],
     says("The server config's `[cad]` section must point at a python and the `cad_build.py` script; "
          "`workers/cad/setup.sh` creates the python.",
          "`physical-cad` is built and installed with the server; `physical-server doctor` says what is missing."),
     PROGRAM),
    ("tool_cad_broken_worker", ["health warns"],
     says("python /nonexistent/python missing, script <GOLDEN>/stubs/cad.py found (run workers/cad/setup.sh, or set "
          "[cad] in the config)",
          "/nonexistent/python is missing (build it with `make`, or set [cad] program in the config)"), PROGRAM),

    ("cli_doctor_sims", ["one installed, one broken", "outdated"], doctor_cad("OK", "<GOLDEN>/stubs/physical-cad"),
     PROGRAM),
    ("cli_doctor", ["all good", "by environment", "last print has no photos", "print log photos=false every=10",
                    "print log photos=true every=0", "tailscale fails", "tailscale missing",
                    "tailscale prints every address", "tailscale prints nonsense", "tailscale, print log, extras",
                    "the service may not write the print log", "the service may not write the roots",
                    "the service may write"], doctor_cad("OK", "<GOLDEN>/stubs/physical-cad"), PROGRAM),
    ("cli_doctor", ["no config file: defaults"], doctor_cad("OK", "<BIN>/physical-cad"),
     "no python to set up: physical-cad is beside the server"),
    ("cli_doctor", ["missing tools and roots", "no roots, data not writable"],
     doctor_cad("WARN", "cad_build unavailable: /nope/cad is missing (build it with `make`, or set [cad] program in the "
                        "config)"), PROGRAM),
    ("config_paths", ["--config wins", "--config with ~", "HOME/.config when XDG_CONFIG_HOME is empty",
                      "PHYSICAL_CONFIG with ~", "XDG_CONFIG_HOME", "default roots with the scratch folder",
                      "empty PHYSICAL_CONFIG"], doctor_cad("OK", "<BIN>/physical-cad"),
     "no python to set up: physical-cad is beside the server"),
    ("config_good", ["comments only", "data_dir home", "device with config", "empty", "every extra", "extra twice",
                     "listen another address", "listen ipv6", "mode ask", "mode design", "model name with symbols",
                     "notify with old key", "roots empty", "roots home", "sims", "slicer and cad", "tailscale false",
                     "two devices and a plugin"], doctor_cad("OK", "<BIN>/physical-cad"), PROGRAM),
    ("config_broken", ["cad unknown (doctor)", "cad unknown (run)"],
     says("expected `python` or `script`", "expected one of `program`, `python`, `script`"),
     "`[cad] program` is a key"),
]

# (scenario, after step, entries, reason): calls the Rust server could not have had
ADDED = [
    (PERMISSIONS, "cad_build", [guide_call("cad_guide", {}, guide_text())], "`cad_guide` needs only read_workspace"),
    ("tool_input_validation", "cad_build: views wrong item", [
        guide_call("cad_guide: not an object", [1],
                   "ERROR. The input to `cad_guide` is not valid: `input` must be of type object but is array. "
                   "Fix these and call the tool again.", True),
        guide_call("cad_guide: several_parts wrong type", {"several_parts": "x"},
                   "ERROR. The input to `cad_guide` is not valid: `input.several_parts` must be of type boolean but is "
                   "string. Fix these and call the tool again.", True),
        guide_call("cad_guide: unknown field", {"zz_unknown": 1}, guide_text()),
    ], "the scenario goes through every tool"),
]


def inflate(value):
    if isinstance(value, dict):
        return run.load_large(value["$large"]) if "$large" in value else {k: inflate(v) for k, v in value.items()}
    if isinstance(value, list):
        return [inflate(v) for v in value]
    return value


def apply(scenario, want, large):
    """-> (the transcript C has to match, entries of this file that do not apply). Long strings go into `large`."""
    want = inflate(want)
    stale = []
    for pattern, steps, change, why in DIFFERENCES:
        if not fnmatch.fnmatch(scenario, pattern):
            continue
        for step in steps:
            found = [i for i, e in enumerate(want) if e["step"] == step]
            before = [repr(want[i]) for i in found]
            for i in found:
                want[i] = change(want[i])
            if not found or all(repr(want[i]) == b for i, b in zip(found, before)):
                stale.append(f"  c_differences.py: nothing to change in `{step}` ({why})")
    for pattern, after, entries, why in ADDED:
        if not fnmatch.fnmatch(scenario, pattern):
            continue
        at = next((i for i, e in enumerate(want) if e["step"] == after), None)
        if at is None:
            stale.append(f"  c_differences.py: no step `{after}` to add after ({why})")
        else:
            want[at + 1:at + 1] = entries
    return run.shrink(want, large), stale
