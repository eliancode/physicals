import hashlib
import json

from . import scenario
from .common import *


@scenario("viewer_app_and_data")
def app(ctx):
    ctx.start()
    r = ctx.request("GET", "/viewer/app")
    version, html = r.json["version"], r.json["html"]
    ctx.literals.append((version, "<VIEWER_VERSION>"))
    ctx.record("version is the hash of the page", "check", ok=hashlib.sha256(html.encode()).hexdigest() == version)
    ctx.http("app", "GET", "/viewer/app")
    ctx.http("app, old version", "GET", "/viewer/app?have=abc", headers={"Origin": "null"})
    ctx.http("app, current version", "GET", f"/viewer/app?have={version}",
             show={"method": "GET", "path": "/viewer/app?have=<VIEWER_VERSION>"})
    ctx.http("app, bad query", "GET", "/viewer/app?have=a&have=b")
    a = file(ctx, model_path=project(ctx, "part.stl", STL))
    req = ctx.get_json(f"/v1/print-requests/{a}")
    g, m = req["gcode"]["sha256"], req["model"]["sha256"]
    design = blob_put(ctx, json.dumps({"format": "physical-design", "version": 1, "pad": "é" * 70000}).encode())
    bad = blob_put(ctx, b"not a mesh")
    for name, query in [("gcode", f"kind=gcode&sha256={g}"), ("gcode page 1", f"kind=gcode&sha256={g}&page=1"),
                        ("gcode page 99", f"kind=gcode&sha256={g}&page=99"), ("model", f"kind=model&sha256={m}"),
                        ("design", f"kind=design&sha256={design}"), ("design page 1", f"kind=design&sha256={design}&page=1"),
                        ("design of a mesh", f"kind=design&sha256={m}"), ("model of junk", f"kind=model&sha256={bad}"),
                        ("gcode of junk", f"kind=gcode&sha256={bad}"), ("simulation of junk", f"kind=simulation&sha256={bad}"),
                        ("unknown file", "kind=model&sha256=" + "0" * 64), ("not a hash", "kind=model&sha256=xx"),
                        ("unknown kind", f"kind=photo&sha256={m}"), ("no kind", f"sha256={m}"), ("no hash", "kind=model"),
                        ("negative page", f"kind=model&sha256={m}&page=-1"), ("no query", ""),
                        ("extra", f"kind=model&sha256={m}&x=1")]:
        ctx.http(f"data: {name}", "GET", f"/viewer/data?{query}")
    ctx.tool("preview_data tool", "preview_data", {"kind": "model", "sha256": m})
    ctx.tool("preview_data page out of range", "preview_data", {"kind": "model", "sha256": m, "page": 5})
    ctx.http("queue card routes are absent without start_print", "GET", "/viewer/queue?token=x")
    ctx.http("start route absent", "POST", "/viewer/queue/start", {})


@scenario("viewer_queue_card")
def card(ctx):
    ctx.start(extra=["start_print"])
    token = ctx.read("data/viewer-token").decode()
    ctx.literals.append((token, "<TOKEN>"))
    a = file(ctx)
    b = file(ctx, title="Two")
    ctx.wait("staged", lambda: len(ctx.get_json("/v1/queue")["on_printer"]) == 2)
    base = "/viewer/queue"
    for name, q in [("no token", ""), ("bad token", "?token=x"), ("ok", f"?token={token}"),
                    ("one request", f"?token={token}&request_id={a}"), ("unknown request", f"?token={token}&request_id=preq_nope")]:
        ctx.http(f"read: {name}", "GET", base + q)
    for name, q in [("no query", ""), ("no device", f"?token={token}"), ("bad token", "?device_id=dev_mock"),
                    ("unknown printer", f"?token={token}&device_id=dev_nope"), ("idle", f"?token={token}&device_id=dev_mock"),
                    ("with request", f"?token={token}&device_id=dev_mock&request_id={a}"),
                    ("unknown request", f"?token={token}&device_id=dev_mock&request_id=preq_nope")]:
        ctx.http(f"print: {name}", "GET", base + "/print" + q)
    def post(step, route, body, ctype="application/json"):
        data = body if isinstance(body, bytes) else json.dumps(body).encode()
        return ctx.http(step, "POST", f"{base}/{route}", data, {"Content-Type": ctype} if ctype else {})
    for route in ["start", "reorder", "remove", "unschedule"]:
        post(f"{route}: no content type", route, {"token": token}, None)
        post(f"{route}: text", route, {"token": token}, "text/plain")
        post(f"{route}: bad json", route, b"{")
        post(f"{route}: no token", route, {})
        post(f"{route}: bad token", route, {"token": "x"})
        post(f"{route}: token only", route, {"token": token})
        ctx.http(f"{route}: preflight", "OPTIONS", f"{base}/{route}")
    t = {"token": token}
    yes = {"bed_clear": True, "filament_loaded": True}
    post("reorder", "reorder", {**t, "order": [b, a]})
    post("reorder stale", "reorder", {**t, "order": [b]})
    post("remove unknown", "remove", {**t, "request_id": "preq_nope"})
    post("start unknown", "start", {**t, "request_id": "preq_nope", **yes})
    post("start unconfirmed", "start", {**t, "request_id": a, "bed_clear": False, "filament_loaded": True})
    post("start bad time", "start", {**t, "request_id": a, **yes, "not_before": "later"})
    post("start past time", "start", {**t, "request_id": a, **yes, "not_before": "2020-01-01T00:00:00Z"})
    import datetime
    later = (datetime.datetime.now(datetime.timezone.utc) + datetime.timedelta(hours=1)).isoformat(timespec="seconds")
    post("schedule", "start", {**t, "request_id": a, **yes, "not_before": later})
    post("unschedule unknown printer", "unschedule", {**t, "device_id": "dev_nope"})
    post("unschedule", "unschedule", {**t, "device_id": "dev_mock", "request_id": a})
    post("start", "start", {**t, "request_id": a, **yes})
    ctx.wait_events(lambda rows: rows[-1]["event"]["type"] == "print_progressed", "the first progress")
    ctx.http("print: running", "GET", f"{base}/print?token={token}&device_id=dev_mock&request_id={a}")
    post("start while busy", "start", {**t, "request_id": b, **yes})
    post("remove the running one", "remove", {**t, "request_id": a})
    post("remove", "remove", {**t, "request_id": b})
    post("remove again", "remove", {**t, "request_id": b})


@scenario("demo_mode")
def demo(ctx):
    ctx.start(args=["--demo"], devices=False)
    for path in ["/health", "/v1/devices", "/v1/queue", "/v1/spools", "/viewer/app", "/viewer/queue"]:
        if path == "/viewer/app":  # absent in demo mode; its 404 is below
            path = "/viewer/data"
        ctx.http(path, "GET", path)
    ctx.http("add spool", "POST", "/v1/spools", {"material": "PLA", "color": "black", "initial_g": 1000})
    ctx.http("spools", "GET", "/v1/spools")
    ctx.mcp("tools/list is empty", {"jsonrpc": "2.0", "id": 1, "method": "tools/list"})
    ctx.mcp("resources/list is empty", {"jsonrpc": "2.0", "id": 1, "method": "resources/list"})
    ctx.tool("no tools", "list_devices")


@scenario("tailscale")
def tailscale(ctx):
    ctx.start(top="tailscale = true")
    ctx.http("loopback", "GET", "/api/versions")
    ctx.http("the tailscale address", "GET", "/api/versions", host="127.0.0.2")
