"""The simulation tools. No engine is downloaded: one test puts a fake CalculiX environment into the store."""
import json
import os

from . import scenario
from .common import *

VTK = """# vtk DataFile Version 3.0
tet
ASCII
DATASET UNSTRUCTURED_GRID
POINTS 4 float
0 0 0 1 0 0 0 1 0 0 0 1
CELLS 1 5
4 0 1 2 3
CELL_TYPES 1
10
POINT_DATA 4
SCALARS stress float 1
LOOKUP_TABLE default
1 2 3 4
VECTORS disp float
0 0 0 0.1 0 0 0 0.1 0 0 0 0.1
"""


def fake_calculix(ctx):
    env = "data/sims/envs/calculix"
    ctx.write(f"{env}/bin/ccx", "#!/bin/sh\ncase \"$1\" in\n  -v) echo 'Version 2.24';;\n  fail) echo '*ERROR: no' >&2; exit 3;;\n"
              "  slow) while :; do :; done;;\n  *) echo \"ran $*\"; printf '%s' '" + VTK + "' > job.vtk;;\nesac\n", 0o755)
    ctx.write(f"{env}/.physical-sim.json", json.dumps({
        "id": "calculix", "catalog_version": "2.24", "specs": ["calculix ==2.24"], "packages": [],
        "installed_at": "2026-12-01T10:00:00+00:00", "check_output": "Version 2.24", "size_bytes": 1234, "exclusive_bytes": 1234}))


@scenario("sims_nothing_installed")
def nothing(ctx):
    ctx.start()
    ctx.tool("list", "list_simulators")
    ctx.tool("list fea", "list_simulators", {"domain": "fea"})
    ctx.tool("list unknown domain", "list_simulators", {"domain": "zzz"})
    ctx.tool("list installed", "list_simulators", {"installed_only": True})
    ctx.tool("info", "simulator_info", {"simulator": "calculix"})
    ctx.tool("info unknown", "simulator_info", {"simulator": "nope"})
    ctx.tool("install unknown", "install_simulator", {"simulator": "nope"})
    ctx.tool("install wait too long", "install_simulator", {"simulator": "calculix", "wait_s": 301})
    ctx.tool("uninstall not installed", "uninstall_simulator", {"simulator": "calculix"})
    ctx.tool("uninstall unknown", "uninstall_simulator", {"simulator": "nope"})
    run = {"simulator": "calculix", "program": "ccx", "cwd": ctx.path("project"), "question": "q", "decision": "d", "assumptions": "a"}
    for name, over in [("not installed", {}), ("unknown simulator", {"simulator": "nope"}), ("timeout 0", {"timeout_s": 0}),
                       ("timeout too long", {"timeout_s": 86401}), ("wait too long", {"wait_s": 301}),
                       ("cwd outside", {"cwd": "/etc"}), ("cwd missing", {"cwd": ctx.path("project/none")}),
                       ("cwd relative", {"cwd": "x"}), ("blank question", {"question": " "})]:
        ctx.tool(f"run: {name}", "run_simulation", {**run, **over})
    ctx.tool("status, none yet", "simulation_status")
    ctx.tool("status unknown", "simulation_status", {"run_id": "run_nope"})
    ctx.tool("status wait without id", "simulation_status", {"wait_s": 1})
    ctx.tool("status limit 0", "simulation_status", {"limit": 0})
    ctx.tool("status limit 51", "simulation_status", {"limit": 51})
    ctx.tool("cancel unknown", "cancel_simulation", {"run_id": "run_nope"})
    ctx.tool("clean cache", "clean_simulator_cache")


@scenario("sims_fake_engine")
def fake(ctx):
    fake_calculix(ctx)
    ctx.start()
    proj = ctx.path("project")
    run = {"simulator": "calculix", "program": "ccx", "args": ["-i", "job"], "cwd": proj, "question": "Does it hold?",
           "decision": "If not, add a rib", "assumptions": "20 N", "wait_s": 30}
    ctx.tool("list installed", "list_simulators", {"installed_only": True})
    ctx.tool("unknown program", "run_simulation", {**run, "program": "nope"})
    ctx.tool("program with a path", "run_simulation", {**run, "program": "../ccx"})
    out = ctx.tool("run", "run_simulation", run)
    rid = out["id"]
    failed = ctx.tool("run that fails", "run_simulation", {**run, "args": ["fail"]}, silent=True)
    ctx.tool("status of the failed one", "simulation_status", {"run_id": failed["id"]})
    ctx.tool("status", "simulation_status", {"run_id": rid})
    card = {"view": "result", "title": "Tet", "results": [{"run_id": rid, "path": "job.vtk"}], "verdict": "ok", "reason": "max 4"}
    ctx.tool("show", "show_simulation", card)
    cancel = ctx.tool("a slow run", "run_simulation", {**run, "args": ["slow"], "wait_s": 0}, silent=True)
    ctx.tool("show a running one", "show_simulation", {**card, "results": [{"run_id": cancel["id"], "path": "job.vtk"}]})
    ctx.tool("uninstall while running", "uninstall_simulator", {"simulator": "calculix"})
    ctx.tool("cancel", "cancel_simulation", {"run_id": cancel["id"]})
    for name, over in [("compare with one", {"view": "compare"}), ("two results in result view", {"results": card["results"] * 2}),
                       ("blank title", {"title": " "}), ("two lines", {"reason": "a\nb"}),
                       ("unknown component", {"fields": [{"array": "stress", "component": "q"}]}),
                       ("zero factor", {"fields": [{"array": "stress", "factor": 0}]}),
                       ("unknown array", {"fields": [{"array": "nope"}]}), ("unknown scale", {"scale": {"mode": "x"}}),
                       ("fixed without range", {"scale": {"mode": "fixed"}}), ("limit without limit", {"scale": {"mode": "limit"}}),
                       ("bad camera", {"camera": "up"}), ("bad step", {"step": "middle"}), ("unknown run", {"results": [{"run_id": "run_nope", "path": "a"}]}),
                       ("missing file", {"results": [{"run_id": rid, "path": "none.vtk"}]}),
                       ("outside", {"results": [{"run_id": rid, "path": "/etc/hostname"}]})]:
        ctx.tool(f"show: {name}", "show_simulation", {**card, **over})
    ctx.tool("uninstall", "uninstall_simulator", {"simulator": "calculix"})
    ctx.tool("list after", "list_simulators", {"installed_only": True})
