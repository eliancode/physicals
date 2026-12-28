"""Shared pieces of the scenarios."""
import hashlib
import json
import os
import shutil

from harness import HERE

PNG = b"\x89PNG\r\n\x1a\n" + b"golden-png"
STL = "solid part\n facet normal 0 0 1\n  outer loop\n   vertex 0 0 0\n   vertex 10 0 0\n   vertex 0 10 5\n  endloop\n endfacet\nendsolid part\n"
CUBE = open(os.path.join(HERE, "fixtures/cube.gcode"), "rb").read()
ALL = ["start_print", "camera", "simulate"]
MOCK_PROFILE_BAMBU = {"preset_family": "bambu-a1", "bed_mm": [256.0, 256.0, 256.0], "materials": ["PLA", "PETG"]}


def project(ctx, name, text):
    return ctx.write(f"project/{ctx.part(name)}", text)


def gcode(ctx, name="cube.gcode", data=CUBE):
    return project(ctx, name, data)


def filing(ctx, **over):
    args = {"device_id": "dev_mock", "title": "Test cube", "file_name": "cube", "note": "test fit of the cube",
            "material": "PLA", "preset_family": "mock", "gcode_path": gcode(ctx)}
    args.update(over)
    return {k: v for k, v in args.items() if v is not None}


def file(ctx, step="file", silent=False, **over):
    out = ctx.tool(step, "file_print_request", filing(ctx, **over), silent=silent)
    if not isinstance(out, dict) or "request_id" not in out:
        raise RuntimeError(f"file_print_request failed: {out}")
    return out["request_id"]


def add_spool(ctx, step="add spool", material="PLA", color="black", grams=1000, **more):
    r = ctx.http(step, "POST", "/v1/spools", {"material": material, "color": color, "initial_g": grams, **more})
    return r.json["id"]


def load(ctx, spool, device="dev_mock", step="load spool"):
    ctx.http(step, "POST", f"/v1/spools/{spool}/load", {"device_id": device} if device else {})


def blob_put(ctx, data):
    """Write a blob straight into the store's on-disk layout, which the C server must read as it is."""
    sha = hashlib.sha256(data).hexdigest()
    ctx.write(f"data/blobs/{sha[:2]}/{sha[2:]}", data)
    return sha


def start_http(ctx, step="start next", **more):
    return ctx.http(step, "POST", "/v1/devices/dev_mock/start-next", {"bed_clear": True, "filament_loaded": True, **more})


def plugin_log(ctx, step="what the printer was asked", clear=True):
    ctx.log_of(step, "ctl/requests.log", clear)
