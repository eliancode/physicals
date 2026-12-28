"""Every tool: permission modes, input validation, valid calls and domain errors."""
import json
import os

from . import scenario
from harness import HERE
from .common import *

LOG_ON = '[print_log]\nenabled = true\nagent_summary = true'


def samples(ctx):
    """One schema-valid input per tool, naming files and ids that need not exist."""
    step = project(ctx, "part.step", "ISO-10303-21;\n")
    py = project(ctx, "part.py", "result = None\n")
    stl = project(ctx, "part.stl", STL)
    return {
        "physical_briefing": {}, "list_devices": {}, "printer_status": {}, "printer_snapshot": {},
        "export_time_lapse": {"request_id": "preq_nope", "folder": ctx.path("project")},
        "queue_status": {}, "show_card": {"view": "queue"}, "list_filament": {}, "list_presets": {"query": "elegoo"},
        "cad_build": {"source": py}, "cad_inspect": {"file": step}, "cad_look": {"file": step, "views": ["iso"]},
        "slice_model": {"model_path": stl, "preset_family": "bambu-a1", "material": "PLA", "quality": "standard"},
        "file_print_request": filing(ctx),
        "start_print": {"request_id": "preq_nope", "bed_clear": True, "filament_loaded": True},
        "unschedule_print": {"device_id": "dev_mock"}, "cancel_print": {"request_id": "preq_nope"},
        "reorder_queue": {"order": ["preq_nope"]}, "remove_from_queue": {"request_id": "preq_nope"},
        "add_spool": {"material": "PLA", "color": "black", "initial_g": 1000},
        "load_spool": {"spool_id": "spool_nope"}, "set_spool_weight": {"spool_id": "spool_nope", "remaining_g": 1},
        "spool_history": {"spool_id": "spool_nope"}, "remove_spool": {"spool_id": "spool_nope"},
        "preview_data": {"kind": "model", "sha256": "0" * 64},
        "file_feedback": {"kind": "complaint", "title": "t", "details": "d"}, "list_feedback": {},
        "record_observation": {"kind": "other", "text": "a fact"}, "recall_observations": {},
        "list_simulators": {"domain": "fea"}, "simulator_info": {"simulator": "calculix"},
        "install_simulator": {"simulator": "nope"}, "uninstall_simulator": {"simulator": "nope"},
        "run_simulation": {"simulator": "calculix", "program": "ccx", "cwd": ctx.path("project"), "question": "q",
                           "decision": "d", "assumptions": "a"},
        "simulation_status": {}, "cancel_simulation": {"run_id": "run_nope"}, "clean_simulator_cache": {},
        "show_simulation": {"view": "result", "title": "t", "results": [{"run_id": "run_nope", "path": "a.vtk"}],
                            "verdict": "ok", "reason": "r"},
        "record_print_summary": {"print_request_id": "preq_nope", "came_out": "good", "text": "t"},
    }


def tool_names(ctx):
    return [t["name"] for t in json.loads(ctx.request("POST", "/mcp", *ctx.mcp_raw(
        {"jsonrpc": "2.0", "id": 1, "method": "tools/list"})).body)["result"]["tools"]]


def permissions(mode, extra):
    def run(ctx):
        ctx.start(mode=mode, extra=extra, sections=LOG_ON)
        args = samples(ctx)
        names = tool_names(ctx)
        ctx.record("tools", "names", names=names, untested=sorted(set(names) - set(args)))
        for name in names:
            ctx.tool(name, name, args.get(name, {}))
    return run


for mode in ["ask", "design", "plan"]:
    scenario(f"permissions_{mode}")(permissions(mode, []))
scenario("permissions_ask_plus_extras")(permissions("ask", ["run_cad", "slice", "request_print", "manage_filament", "write_workspace"]))


def wrong(schema):
    kind = schema.get("type")
    return {"string": 5, "integer": "x", "number": "x", "boolean": "x", "array": "x", "object": "x"}.get(kind, [None])


@scenario("tool_input_validation")
def validation(ctx):
    ctx.start(extra=ALL, sections=LOG_ON)
    tools = json.loads(ctx.request("POST", "/mcp", *ctx.mcp_raw({"jsonrpc": "2.0", "id": 1, "method": "tools/list"})).body)["result"]["tools"]
    valid = samples(ctx)
    for tool in tools:
        name, schema = tool["name"], tool["inputSchema"]
        props, required = schema.get("properties", {}), schema.get("required", [])
        if required:
            ctx.tool(f"{name}: empty", name, {})
            ctx.tool(f"{name}: required are null", name, {k: None for k in required})
        ctx.tool(f"{name}: not an object", name, [1])
        for key, sub in props.items():
            base = dict(valid.get(name, {}))
            ctx.tool(f"{name}: {key} wrong type", name, {**base, key: wrong(sub)})
            if "enum" in sub:
                ctx.tool(f"{name}: {key} not in enum", name, {**base, key: "nope"})
            if sub.get("type") == "array":
                ctx.tool(f"{name}: {key} wrong item", name, {**base, key: [5]})
            if sub.get("type") in ("integer", "number"):
                for n in [-1, 0, 1.5, 100000]:
                    ctx.tool(f"{name}: {key} = {n}", name, {**base, key: n}) if name not in ("file_print_request",) else None
        if not required:
            ctx.tool(f"{name}: unknown field", name, {"zz_unknown": 1})


@scenario("tool_reads")
def reads(ctx):
    ctx.start(extra=ALL)
    ctx.tool("list_devices", "list_devices")
    ctx.tool("printer_status", "printer_status")
    ctx.tool("printer_status by id", "printer_status", {"device_id": " dev_mock "})
    ctx.tool("printer_status blank id", "printer_status", {"device_id": " "})
    ctx.tool("printer_status unknown", "printer_status", {"device_id": "dev_nope"})
    ctx.tool("printer_snapshot: the plugin has no camera", "printer_snapshot")
    ctx.tool("printer_snapshot unknown", "printer_snapshot", {"device_id": "dev_nope"})
    ctx.printer(status={"state": "printing", "progress": 0.5, "job_file": "dir/thing.gcode"})
    ctx.wait_device("printing")
    ctx.tool("list_devices while printing", "list_devices")
    ctx.tool("show print, a job not filed here", "show_card", {"view": "print"})
    ctx.printer(fail={"status": {"kind": "other", "message": "broken"}})
    ctx.tool("list_devices, status fails", "list_devices")
    ctx.tool("printer_status, status fails", "printer_status")
    ctx.tool("queue_status, status fails", "queue_status")
    ctx.printer()
    ctx.wait_device("idle")
    ctx.tool("queue_status empty", "queue_status")
    ctx.tool("queue_status unknown request", "queue_status", {"request_id": "preq_nope"})
    ctx.tool("queue_status blank request", "queue_status", {"request_id": "  "})
    ctx.tool("list_filament empty", "list_filament")
    for view in ["queue", "printers", "filament", "model", "design", "print"]:
        ctx.tool(f"show_card {view}", "show_card", {"view": view})
    ctx.tool("show_card model", "show_card", {"view": "model", "model_sha256": " " + "A" * 64})
    ctx.tool("show_card model bad hash", "show_card", {"view": "model", "model_sha256": "abc"})
    ctx.tool("show_card design, not stored", "show_card", {"view": "design", "design_sha256": "a" * 64})
    ctx.tool("show_card design, not a design", "show_card", {"view": "design", "design_sha256": blob_put(ctx, b"{}")})
    design = blob_put(ctx, b'{"format":"physical-design","version":1}')
    ctx.tool("show_card design", "show_card", {"view": "design", "design_sha256": design})
    ctx.tool("show_card design tab", "show_card", {"view": "design", "design_sha256": design, "tab": "steps"})
    ctx.tool("show_card print unknown printer", "show_card", {"view": "print", "device_id": "dev_nope"})
    ctx.tool("list_presets", "list_presets")
    ctx.tool("list_presets filtered", "list_presets", {"query": " BAMBU "})
    ctx.tool("list_presets none", "list_presets", {"query": "zzz"})
    ctx.tool("unschedule nothing", "unschedule_print", {"device_id": "dev_mock"})
    ctx.tool("unschedule unknown printer", "unschedule_print", {"device_id": "dev_nope"})


@scenario("tool_filament")
def filament(ctx):
    ctx.start()
    base = {"material": " PLA ", "color": " black ", "initial_g": 1000}
    a = ctx.tool("add", "add_spool", base)["spool_id"]
    b = ctx.tool("add with brand and diameter", "add_spool", {**base, "brand": " Acme ", "diameter_mm": 2.85})["spool_id"]
    for name, over in [("blank material", {"material": " "}), ("blank color", {"color": ""}), ("zero", {"initial_g": 0}),
                       ("too much", {"initial_g": 20001}), ("thin", {"diameter_mm": 0.5}), ("thick", {"diameter_mm": 3.5}),
                       ("blank brand", {"brand": "  "}), ("unknown field", {"zz": 1})]:
        ctx.tool(f"add: {name}", "add_spool", {**base, **over})
    ctx.tool("load", "load_spool", {"spool_id": f" {a} ", "device_id": "dev_mock"})
    ctx.tool("load unknown printer", "load_spool", {"spool_id": a, "device_id": "dev_nope"})
    ctx.tool("load unknown spool", "load_spool", {"spool_id": "spool_nope", "device_id": "dev_mock"})
    ctx.tool("unload with blank device", "load_spool", {"spool_id": a, "device_id": " "})
    ctx.tool("unload unknown spool", "load_spool", {"spool_id": "spool_nope"})
    ctx.tool("weigh", "set_spool_weight", {"spool_id": a, "remaining_g": 500.5, "note": "scale"})
    ctx.tool("weigh too much", "set_spool_weight", {"spool_id": a, "remaining_g": 1001})
    ctx.tool("weigh long note", "set_spool_weight", {"spool_id": a, "remaining_g": 400, "note": "n" * 301})
    ctx.tool("weigh unknown", "set_spool_weight", {"spool_id": "spool_nope", "remaining_g": 1})
    ctx.tool("history", "spool_history", {"spool_id": a})
    ctx.tool("history unknown", "spool_history", {"spool_id": "spool_nope"})
    ctx.tool("list", "list_filament")
    ctx.tool("remove", "remove_spool", {"spool_id": b})
    ctx.tool("remove again", "remove_spool", {"spool_id": b})
    ctx.tool("history of removed", "spool_history", {"spool_id": b})
    ctx.tool("list after", "list_filament")


@scenario("tool_file_print_request")
def filing_errors(ctx):
    ctx.start()
    spool = ctx.tool("add PETG", "add_spool", {"material": "PETG", "color": "red", "initial_g": 1000})["spool_id"]
    tiny = ctx.tool("add a nearly empty PLA", "add_spool", {"material": "PLA", "color": "blue", "initial_g": 5})["spool_id"]
    gp = gcode(ctx)
    ctx.write("outside/far.gcode", CUBE)
    os.symlink(ctx.path("outside/far.gcode"), ctx.path("project/link.gcode"))
    project(ctx, "nothing.gcode", "; no moves\n")
    project(ctx, "binary.gcode", b"\xff\xfe\x00")
    project(ctx, "cold.gcode", CUBE.replace(b"M109 S", b"; M109 S").replace(b"M104 S", b"; M104 S"))
    project(ctx, "far.gcode", CUBE.replace(b"X118", b"X918"))
    stl = project(ctx, "part.stl", STL)
    cases = [("blank title", {"title": " "}), ("long title", {"title": "t" * 121}), ("blank note", {"note": ""}),
             ("long note", {"note": "n" * 4001}), ("bad file name", {"file_name": "My Part.gcode"}),
             ("long file name", {"file_name": "a" * 33}), ("empty file name", {"file_name": " "}),
             ("hyphen end", {"file_name": "a-"}), ("unknown printer", {"device_id": "dev_nope"}),
             ("time lapse without camera", {"time_lapse": True}), ("no gcode", {"gcode_path": None}),
             ("both gcode", {"gcode_sha256": "0" * 64}), ("bad sha", {"gcode_path": None, "gcode_sha256": "xyz"}),
             ("unknown sha", {"gcode_path": None, "gcode_sha256": "0" * 64}), ("relative path", {"gcode_path": "cube.gcode"}),
             ("missing file", {"gcode_path": ctx.path("project/nope.gcode")}), ("blank path", {"gcode_path": " "}),
             ("outside the roots", {"gcode_path": ctx.path("outside/far.gcode")}),
             ("dot dot", {"gcode_path": ctx.path("project/../outside/far.gcode")}),
             ("symlink out", {"gcode_path": ctx.path("project/link.gcode")}), ("a folder", {"gcode_path": ctx.path("project")}),
             ("bad model sha", {"model_sha256": "1"}), ("both models", {"model_sha256": "0" * 64, "model_path": stl}),
             ("unknown model sha", {"model_sha256": "0" * 64}), ("settings not scalar", {"settings": {"a": [1]}}),
             ("wrong material", {"material": "ABS"}), ("wrong family", {"preset_family": "elegoo-cc2"}),
             ("nothing to print", {"gcode_path": ctx.path("project/nothing.gcode")}),
             ("not text", {"gcode_path": ctx.path("project/binary.gcode")}),
             ("no heating", {"gcode_path": ctx.path("project/cold.gcode")}),
             ("off the bed", {"gcode_path": ctx.path("project/far.gcode")}),
             ("unknown spool", {"spool_id": "spool_nope"}), ("spool of another material", {"spool_id": spool}),
             ("spool too empty", {"spool_id": tiny})]
    for name, over in cases:
        ctx.tool(name, "file_print_request", filing(ctx, **over))
    ctx.tool("filed with everything", "file_print_request",
             filing(ctx, model_path=stl, settings={"walls": 3, "supports": False, "quality": "standard"}, spool_id=" "))
    ctx.tool("same file name again", "file_print_request", filing(ctx))
    ctx.tool("same file name a third time, by sha", "file_print_request",
             filing(ctx, gcode_path=None, gcode_sha256=__import__("hashlib").sha256(CUBE).hexdigest(),
                    model_sha256=__import__("hashlib").sha256(STL.encode()).hexdigest(), preset_family=""))
    threemf = project(ctx, "part.3mf", "PK-not-really")
    thumb = CUBE.replace(b"\n", b"\n; thumbnail begin 1x1 24\n; " + __import__("base64").b64encode(PNG) + b"\n; thumbnail end\n", 1)
    project(ctx, "thumb.gcode", thumb)
    ctx.tool("filed with a picture and a 3mf", "file_print_request",
             filing(ctx, file_name="thumb", model_path=threemf, gcode_path=ctx.path("project/thumb.gcode")))
    pictures = sorted(os.listdir(ctx.path("data/pictures"))) if os.path.isdir(ctx.path("data/pictures")) else []
    ctx.record("pictures written", "files", names=pictures)
    ctx.tool("queue after", "queue_status")


@scenario("tool_feedback_and_memory")
def feedback(ctx):
    ctx.start(sections=LOG_ON)
    ctx.tool("empty feedback list", "list_feedback")
    base = {"kind": "complaint", "title": " A title ", "details": "Details"}
    ctx.tool("file", "file_feedback", {**base, "tool": "slice_model", "thread_id": " t1 "})
    ctx.tool("file a long one", "file_feedback", {"kind": "feature_request", "title": "x", "details": "é" * 400, "tool": " "})
    for name, over in [("blank title", {"title": " "}), ("blank details", {"details": ""}), ("long title", {"title": "t" * 121}),
                       ("long details", {"details": "d" * 4001}), ("long tool", {"tool": "t" * 101}),
                       ("long thread", {"thread_id": "t" * 101})]:
        ctx.tool(name, "file_feedback", {**base, **over})
    ctx.tool("list", "list_feedback")
    ctx.log_of("feedback file", "data/feedback.jsonl")
    ctx.tool("empty memory", "recall_observations")
    proj = ctx.path("project")
    project(ctx, "a.txt", "x")
    ctx.tool("record machine-wide", "record_observation", {"kind": "printer", "text": " The bed is warped. "})
    ctx.tool("record for a project", "record_observation",
             {"kind": "print", "text": "Hook printed fine", "project": proj + "/", "print_request_id": "preq_abc", "thread_id": "t"})
    for name, args in [("blank text", {"text": " "}), ("long text", {"text": "x" * 501}), ("bad request id", {"print_request_id": "abc"}),
                       ("long thread", {"thread_id": "t" * 101}), ("project a file", {"project": proj + "/a.txt"}),
                       ("project missing", {"project": proj + "/none"}), ("project relative", {"project": "x"}),
                       ("project outside", {"project": "/etc"}), ("unknown field", {"zz": 1})]:
        ctx.tool(f"record: {name}", "record_observation", {"kind": "other", "text": "t", **args})
    ctx.tool("recall all", "recall_observations")
    ctx.tool("recall project", "recall_observations", {"project": proj})
    ctx.tool("recall kind", "recall_observations", {"kind": "printer"})
    ctx.tool("recall query", "recall_observations", {"query": "HOOK fine"})
    ctx.tool("recall nothing", "recall_observations", {"query": "zzz"})
    ctx.tool("recall one", "recall_observations", {"limit": 1})
    ctx.tool("recall limit 201", "recall_observations", {"limit": 201})
    ctx.tool("recall unknown field", "recall_observations", {"zz": 1})
    ctx.log_of("observations file", "data/observations.jsonl")
    ctx.log_of("print log file", "data/print-log.jsonl")


@scenario("tool_cad")
def cad(ctx):
    ctx.start()
    proj = ctx.path("project")
    py = project(ctx, "part.py", "# behave:ok\n")
    ctx.tool("build", "cad_build", {"source": py})
    ctx.tool("build with name and views", "cad_build", {"source": py, "name": "My_part-2", "views": ["iso", "x=0"]})
    for behave in ["assembly", "no_stl", "lost_stl", "error", "bare_error", "garbage", "silent", "exit1"]:
        ctx.tool(f"build: {behave}", "cad_build", {"source": project(ctx, f"{behave}.py", f"# behave:{behave}\n")})
    project(ctx, "notes.txt", "x")
    for name, args in [("bad name", {"source": py, "name": "a b"}), ("long name", {"source": py, "name": "a" * 65}),
                       ("not python", {"source": proj + "/notes.txt"}), ("missing", {"source": proj + "/no.py"}),
                       ("relative", {"source": "part.py"}), ("outside", {"source": "/etc/hostname"}),
                       ("five views", {"source": py, "views": ["iso"] * 5})]:
        ctx.tool(f"build: {name}", "cad_build", args)
    os.makedirs(proj + "/ro")
    ro = project(ctx, "ro/part.py", "# behave:ok\n")
    os.chmod(proj + "/ro", 0o555)
    ctx.tool("build in a read-only folder", "cad_build", {"source": ro})
    os.chmod(proj + "/ro", 0o755)
    step = project(ctx, "a.step", "behave:ok\n")
    other = project(ctx, "b.STP", "behave:ok\n")
    ctx.tool("inspect", "cad_inspect", {"file": step})
    ctx.tool("inspect against and compare", "cad_inspect", {"file": step, "against": [other, step], "compare_to": other})
    for behave in ["error", "bare_error", "garbage", "silent", "exit1"]:
        ctx.tool(f"inspect: {behave}", "cad_inspect", {"file": project(ctx, f"{behave}.step", f"behave:{behave}\n")})
    ctx.tool("inspect: not step", "cad_inspect", {"file": py})
    ctx.tool("inspect: against not step", "cad_inspect", {"file": step, "against": [py]})
    ctx.tool("inspect: nine others", "cad_inspect", {"file": step, "against": [other] * 9})
    ctx.tool("look", "cad_look", {"file": step, "views": ["iso"]})
    ctx.tool("look with and zoom", "cad_look", {"file": step, "views": ["top", "z=2.5"], "with": [other], "zoom": {"at": [1, 2.5, -3], "size": 10}})
    ctx.tool("look: no views", "cad_look", {"file": step, "views": []})
    ctx.tool("look: five views", "cad_look", {"file": step, "views": ["iso"] * 5})
    ctx.tool("look: zoom size 0", "cad_look", {"file": step, "views": ["iso"], "zoom": {"at": [0, 0, 0], "size": 0}})
    ctx.tool("look: zoom two numbers", "cad_look", {"file": step, "views": ["iso"], "zoom": {"at": [0, 0], "size": 1}})
    ctx.tool("look: zoom missing", "cad_look", {"file": step, "views": ["iso"], "zoom": {}})
    ctx.log_of("what the worker was run with", "cad.log")


@scenario("tool_cad_broken_worker")
def cad_broken(ctx):
    config = ctx.config()
    text = open(config).read()
    text = text.replace(f'program = "{HERE}/stubs/physical-cad"', 'program = "/nonexistent/python"')  # --c
    ctx.write("server.toml", text.replace(f'python = "{HERE}/stubs/cad.py"', 'python = "/nonexistent/python"'))
    ctx.start(config)
    py = project(ctx, "part.py", "x\n")
    ctx.tool("no python", "cad_build", {"source": py})
    ctx.tool("no python, inspect", "cad_inspect", {"file": project(ctx, "a.step", "x")})
    ctx.http("health warns", "GET", "/health")


@scenario("tool_slice")
def slicing(ctx):
    ctx.printer(profile=MOCK_PROFILE_BAMBU)
    ctx.start()
    stl = project(ctx, "bracket.stl", STL)
    base = {"model_path": stl, "preset_family": "bambu-a1", "material": "PLA", "quality": "standard"}
    out = ctx.tool("slice", "slice_model", base)
    ctx.log_of("what Orca was run with", "orca.log", True)
    ctx.record("gcode written next to the model", "check", same=ctx.read("project/bracket.gcode") == CUBE)
    ctx.tool("file what was sliced", "file_print_request",
             filing(ctx, preset_family="bambu-a1", gcode_path=None, gcode_sha256=out["gcode"]["sha256"], model_sha256=out["model"]["sha256"]))
    ctx.tool("case and overrides", "slice_model", {**base, "preset_family": " BAMBU-A1 ", "material": "petg", "quality": "fine",
             "supports": True, "overrides": {"wall_loops": 4, "brim_type": "no_brim", "x": True}})
    ctx.log_of("what Orca was run with, overrides", "orca.log", True)
    for name, over in [("not a model", {"model_path": ctx.path("project/bracket.obj")}), ("unknown family", {"preset_family": "nope"}),
                       ("unknown material", {"material": "WOOD"}), ("unknown quality", {"quality": "best"}),
                       ("unknown override", {"overrides": {"no_such_setting": 1}}), ("override not scalar", {"overrides": {"a": {}}}),
                       ("missing", {"model_path": ctx.path("project/no.stl")}), ("relative", {"model_path": "a.stl"}),
                       ("outside", {"model_path": "/etc/nothing.stl"})]:
        ctx.tool(f"slice: {name}", "slice_model", {**base, **over})
    for marker in ["FAIL", "FAILJSON", "STABILITY", "NOGCODE"]:
        p = project(ctx, f"{marker.lower()}.3mf", marker)
        ctx.tool(f"slice: orca {marker}", "slice_model", {**base, "model_path": p})
    ctx.tool("stability alert with supports", "slice_model", {**base, "model_path": ctx.path("project/stability.3mf"), "supports": True})
    ctx.tool("a family with a printer picture, no mesh", "slice_model", {**base, "preset_family": "elegoo-cc2"})
    left = os.listdir(ctx.path("data/slicer-work")) if os.path.isdir(ctx.path("data/slicer-work")) else []
    ctx.record("work folders left behind", "check", left=len(left))


@scenario("tool_slice_without_orca")
def no_orca(ctx):
    config = ctx.config()
    text = open(config).read()
    ctx.write("server.toml", text.replace(f'orca_path = "{HERE}/stubs/orca"', 'orca_path = "/nonexistent/orca"'))
    ctx.start(config)
    stl = project(ctx, "a.stl", STL)
    ctx.tool("configured orca missing", "slice_model", {"model_path": stl, "preset_family": "bambu-a1", "material": "PLA", "quality": "standard"})
    ctx.http("health warns", "GET", "/health")
    ctx.stop()
    ctx.write("server.toml", text.replace(f'orca_path = "{HERE}/stubs/orca"', ""))
    ctx.start(config)
    ctx.tool("no orca anywhere", "slice_model", {"model_path": stl, "preset_family": "bambu-a1", "material": "PLA", "quality": "standard"})
    ctx.http("health warns, none found", "GET", "/health")
