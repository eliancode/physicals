import json
import time

from . import scenario
from .common import *

ROUTES = ["/health", "/api/versions", "/v1/devices", "/v1/devices/dev_mock/status", "/v1/devices/dev_mock/start-next",
          "/v1/print-requests/x", "/v1/print-requests/x/cancel", "/v1/queue", "/v1/queue/reorder", "/v1/spools",
          "/v1/spools/x/load", "/v1/spools/x/weight", "/v1/spools/x/history", "/v1/spools/x", "/v1/blobs/x",
          "/v1/stream", "/mcp", "/viewer/data", "/viewer/app", "/viewer/queue", "/viewer/queue/print",
          "/viewer/queue/start", "/viewer/queue/reorder", "/viewer/queue/remove", "/viewer/queue/unschedule"]


@scenario("health_and_routing")
def health(ctx):
    ctx.start()
    ctx.http("health", "GET", "/health")
    ctx.http("versions", "GET", "/api/versions")
    for path in ["/", "/nothing", "/v1", "/v1/", "/v1/nothing", "/v7/devices", "/v7", "/v10/x", "/v0", "/v", "/vx/a",
                 "/v1x", "/V1/devices", "/health/", "//health", "/api", "/api/versions/", "/v1/devices/", "/v2",
                 "/v1/devices/dev_mock", "/mcp/", "/viewer", "/health?x=1", "/%68ealth"]:
        ctx.http(f"GET {path}", "GET", path)
    ctx.http("POST unknown version", "POST", "/v9/queue", b"{}")
    for name, raw in [("garbage", b"garbage\r\n\r\n"), ("bad version", b"GET /health HTTP/9.9\r\nHost: x\r\n\r\n"),
                      ("no host", b"GET /health HTTP/1.1\r\nConnection: close\r\n\r\n"),
                      ("http 1.0", b"GET /api/versions HTTP/1.0\r\n\r\n"),
                      ("bad header", b"GET /health HTTP/1.1\r\nBad Header\r\n\r\n")]:
        ctx.http(f"malformed: {name}", "GET", "/", raw=raw)


@scenario("methods_head_options")
def methods(ctx):
    ctx.start(extra=["start_print"])
    for path in ROUTES:
        for method in ["HEAD", "OPTIONS", "PUT"]:
            ctx.http(f"{method} {path}", method, path)
    for method, path in [("POST", "/health"), ("DELETE", "/v1/queue"), ("POST", "/v1/devices"), ("DELETE", "/v1/spools"),
                         ("GET", "/v1/queue/reorder"), ("GET", "/v1/spools/x"), ("PATCH", "/v1/spools/x"),
                         ("POST", "/viewer/app"), ("POST", "/viewer/data"), ("POST", "/viewer/queue"),
                         ("GET", "/viewer/queue/start"), ("GET", "/mcp"), ("DELETE", "/mcp"), ("PATCH", "/mcp"),
                         ("BREW", "/health")]:
        ctx.http(f"{method} {path}", method, path)
    cors = {"Origin": "https://evil.example", "Access-Control-Request-Method": "POST",
            "Access-Control-Request-Headers": "content-type"}
    for path in ["/mcp", "/v1/queue/reorder", "/viewer/queue/start", "/health"]:
        ctx.http(f"preflight {path}", "OPTIONS", path, headers=cors)
    for path in ["/health", "/v1/queue", "/viewer/app?have=x", "/viewer/data?kind=model&sha256=x", "/mcp"]:
        ctx.http(f"GET with Origin {path}", "GET", path, headers={"Origin": "https://evil.example"})


@scenario("devices")
def devices(ctx):
    ctx.start()
    ctx.http("list", "GET", "/v1/devices")
    ctx.http("status", "GET", "/v1/devices/dev_mock/status")
    ctx.http("status of an unknown printer", "GET", "/v1/devices/dev_nope/status")
    ctx.http("status, id with spaces", "GET", "/v1/devices/a%20b/status")
    ctx.http("status, not utf-8 id", "GET", "/v1/devices/%ff/status")
    ctx.printer(status={"state": "printing", "progress": 0.5, "layer": 3, "total_layers": 10, "remaining_s": 120,
                        "nozzle_c": 210.5, "bed_c": 60, "job_file": "other.gcode", "message": "hi", "extra": 1})
    ctx.wait_device("printing")
    ctx.http("status while printing", "GET", "/v1/devices/dev_mock/status")
    ctx.printer(status={"state": "printing", "progress": 7})
    ctx.wait("clamp", lambda: ctx.get_json("/v1/devices/dev_mock/status")["progress"] == 1.0)
    ctx.http("progress above 1 is clamped", "GET", "/v1/devices/dev_mock/status")
    ctx.printer(status={"state": "finished", "job_cancelled": True})
    ctx.wait_device("finished")
    ctx.http("status, stopped job", "GET", "/v1/devices/dev_mock/status")
    # The server's 10 s poll logs the printer as offline. Wait for that, or `event_seq` below depends on when it ran.
    ctx.printer(fail={"status": {"kind": "unreachable", "message": "it is broken"}})
    ctx.wait_events(lambda rows: rows[-1]["event"]["type"] == "device_state_changed"
                    and rows[-1]["event"]["status"]["state"] == "offline", "the offline event")
    for kind in ["unreachable", "refused", "unsupported", "other"]:
        if kind == "refused":
            time.sleep(0.2)  # printer.py pushes "idle" up to 50 ms after the override ends: logged by now, not before
        ctx.printer(fail={"status": {"kind": kind, "message": "it is broken"}})
        ctx.http(f"status fails: {kind}", "GET", "/v1/devices/dev_mock/status")
        ctx.http(f"list, status fails: {kind}", "GET", "/v1/devices")
        ctx.http(f"health, status fails: {kind}", "GET", "/health",
                 show={"method": "GET", "path": "/health", "note": kind})
    ctx.printer(status={"state": "nonsense"})
    ctx.http("status is not a known state", "GET", "/v1/devices/dev_mock/status")


@scenario("devices_plugin_dies")
def plugin_dies(ctx):
    ctx.start(plugin_opts="restart_backoff_ms = 600000\nrestart_backoff_max_ms = 600000\ncall_timeout_ms = 1500")
    ctx.printer(exit=["status"])
    ctx.http("status, plugin dies on it", "GET", "/v1/devices/dev_mock/status")
    ctx.http("status while it is down", "GET", "/v1/devices/dev_mock/status")
    ctx.http("health while it is down", "GET", "/health")


@scenario("devices_none_and_broken")
def none(ctx):
    ctx.start(printer=False, devices=False)
    ctx.http("no printers", "GET", "/v1/devices")
    ctx.http("health", "GET", "/health")
    ctx.tool("list_devices with none", "list_devices")
    ctx.tool("printer_status with none", "printer_status")
    ctx.tool("printer_snapshot with none", "printer_snapshot")
    ctx.stop()
    ctx.start(printer=False, devices=False, sections='[[devices]]\nid = "dev_x"\ndriver = "nope"\n'
              '[[devices]]\nid = "dev_y"\ndriver = "gone"\n[[plugins]]\nid = "gone"\ncommand = ["/nonexistent/plugin"]')
    ctx.http("devices that did not load", "GET", "/v1/devices")
    ctx.http("health with devices that did not load", "GET", "/health")


@scenario("spools")
def spools(ctx):
    ctx.start()
    ctx.http("empty list", "GET", "/v1/spools")
    a = add_spool(ctx)
    b = add_spool(ctx, "add with everything", "PETG", "red", 750.5, brand="Acme", diameter_mm=2.85, extra="ignored")
    post = lambda step, body, headers=None: ctx.http(step, "POST", "/v1/spools", body, headers)
    base = {"material": "PLA", "color": "black", "initial_g": 1000}
    for name, over in [("empty material", {"material": " "}), ("empty color", {"color": ""}), ("zero grams", {"initial_g": 0}),
                       ("negative grams", {"initial_g": -1}), ("too many grams", {"initial_g": 20000.5}),
                       ("huge grams", {"initial_g": 1e300}), ("grams as text", {"initial_g": "1000"}),
                       ("zero diameter", {"diameter_mm": 0}), ("large diameter", {"diameter_mm": 5.1}),
                       ("diameter 5", {"diameter_mm": 5}), ("null brand", {"brand": None}), ("material number", {"material": 3}),
                       ("material null", {"material": None}), ("limit grams", {"initial_g": 20000})]:
        post(name, {**base, **over})
    post("missing fields", {})
    post("array body", [1, 2])
    post("string body", b'"PLA"', {"Content-Type": "application/json"})
    post("bad json", b"{nope", {"Content-Type": "application/json"})
    post("truncated json", b'{"material":', {"Content-Type": "application/json"})
    post("trailing text", b'{} x', {"Content-Type": "application/json"})
    post("empty body", b"", {"Content-Type": "application/json"})
    post("no content type", json.dumps(base).encode())
    post("text content type", json.dumps(base).encode(), {"Content-Type": "text/plain"})
    post("json with charset", json.dumps(base).encode(), {"Content-Type": "application/json; charset=utf-8"})
    post("vendor json", json.dumps(base).encode(), {"Content-Type": "application/vnd.x+json"})
    big = b'{"material":"' + b"a" * (2 * 1024 * 1024) + b'"}'
    ctx.http("oversized body", "POST", "/v1/spools", big, {"Content-Type": "application/json"},
             show={"method": "POST", "path": "/v1/spools", "note": "2 MiB body"})
    ctx.http("list after adding", "GET", "/v1/spools")
    load(ctx, a, step="load")
    load(ctx, a, step="load again")
    load(ctx, b, step="load another into the same printer")
    ctx.http("list shows one loaded", "GET", "/v1/spools")
    for name, body in [("empty body", b""), ("blank body", b"  \n"), ("empty object", b"{}"), ("null device", b'{"device_id":null}'),
                       ("unknown printer", b'{"device_id":"dev_nope"}'), ("bad json", b"{x"), ("wrong shape", b'{"device_id":5}'),
                       ("array", b"[]"), ("unknown field", b'{"nope":1}')]:
        ctx.http(f"load: {name}", "POST", f"/v1/spools/{a}/load", body)
    ctx.http("load an unknown spool", "POST", "/v1/spools/spool_nope/load", {"device_id": "dev_mock"})
    weigh = lambda step, body, sid=a, **kw: ctx.http(step, "POST", f"/v1/spools/{sid}/weight", body, **kw)
    weigh("weigh", {"remaining_g": 812.25, "note": "  on the scale  "})
    weigh("weigh zero, blank note", {"remaining_g": 0, "note": " "})
    weigh("weigh more than new", {"remaining_g": 1000.5})
    weigh("weigh negative", {"remaining_g": -0.5})
    weigh("weigh unknown spool", {"remaining_g": 1}, "spool_nope")
    weigh("weigh without grams", {})
    weigh("weigh, bad json", b"{", headers={"Content-Type": "application/json"})
    weigh("weigh, no content type", b'{"remaining_g":1}')
    ctx.http("history", "GET", f"/v1/spools/{a}/history")
    ctx.http("history of unknown", "GET", "/v1/spools/spool_nope/history")
    ctx.http("delete", "DELETE", f"/v1/spools/{a}")
    ctx.http("delete again", "DELETE", f"/v1/spools/{a}")
    ctx.http("history of a removed spool", "GET", f"/v1/spools/{a}/history")
    ctx.http("weigh a removed spool", "POST", f"/v1/spools/{a}/weight", {"remaining_g": 1})
    ctx.http("list at the end", "GET", "/v1/spools")


@scenario("blobs")
def blobs(ctx):
    ctx.start()
    binary_stl = b"x" * 80 + (1).to_bytes(4, "little") + b"\0" * 50
    kinds = {"step": b"ISO-10303-21;\nHEADER;\n", "gltf": b"glTF\x02\0\0\0rest", "png": PNG, "ascii stl": STL.encode(),
             "binary stl": binary_stl, "gcode": b"; a print\nG28\nG1 X1\n", "html": b"<html><script>x</script></html>",
             "svg": b'<svg xmlns="http://www.w3.org/2000/svg"/>', "empty": b"", "bytes": bytes(range(256)),
             "not quite stl": b"solid thing\n", "late gcode": b"\n" * 45 + b"G28\n", "m104": b"M104 S200\n",
             "triangle count off": binary_stl + b"\0"}
    for name, data in kinds.items():
        sha = blob_put(ctx, data)
        ctx.http(name, "GET", f"/v1/blobs/{sha}")
    sha = blob_put(ctx, PNG)
    path = f"/v1/blobs/{sha}"
    for name, value in [("same", f'"{sha}"'), ("list", f'"x", "{sha}"'), ("star", "*"), ("other", '"abc"'),
                        ("unquoted", sha), ("weak", f'W/"{sha}"')]:
        ctx.http(f"If-None-Match {name}", "GET", path, headers={"If-None-Match": value})
    ctx.http("HEAD", "HEAD", path)
    ctx.http("Range is ignored", "GET", path, headers={"Range": "bytes=0-3"})
    missing = "0" * 64
    ctx.http("missing", "GET", f"/v1/blobs/{missing}")
    ctx.http("missing but If-None-Match", "GET", f"/v1/blobs/{missing}", headers={"If-None-Match": "*"})
    for name, bad in [("short", "abc"), ("upper", sha.upper()), ("not hex", "g" * 64), ("long", "a" * 65), ("dots", "..%2f..")]:
        ctx.http(f"bad id: {name}", "GET", f"/v1/blobs/{bad}")
    broken = blob_put(ctx, b"original")
    ctx.write(f"data/blobs/{broken[:2]}/{broken[2:]}", b"tampered")
    ctx.http("corrupted on disk", "GET", f"/v1/blobs/{broken}")


@scenario("queue_and_requests")
def queue(ctx):
    ctx.start()
    ctx.http("empty queue", "GET", "/v1/queue")
    ctx.http("unknown request", "GET", "/v1/print-requests/preq_nope")
    ctx.http("cancel unknown", "POST", "/v1/print-requests/preq_nope/cancel")
    ctx.http("reorder nothing", "POST", "/v1/queue/reorder", {"order": []})
    a = file(ctx)
    b = file(ctx, title="Second")
    c = file(ctx, title="Third")
    ctx.http("queue of three", "GET", "/v1/queue")
    ctx.http("get one", "GET", f"/v1/print-requests/{b}")
    ctx.http("health counts the waiting", "GET", "/health")
    reorder = lambda step, body, **kw: ctx.http(step, "POST", "/v1/queue/reorder", body, **kw)
    reorder("reorder", {"order": [c, a, b]})
    reorder("same order", {"order": [c, a, b]})
    reorder("duplicate", {"order": [a, a, b]})
    reorder("missing one", {"order": [a, b]})
    reorder("unknown one", {"order": [a, b, c, "preq_nope"]})
    reorder("no field", {})
    reorder("wrong type", {"order": "x"})
    reorder("numbers", {"order": [1]})
    reorder("bad json", b"[", headers={"Content-Type": "application/json"})
    reorder("no content type", b'{"order":[]}')
    ctx.http("queue reordered", "GET", "/v1/queue")
    ctx.http("cancel queued", "POST", f"/v1/print-requests/{a}/cancel")
    ctx.http("cancel twice", "POST", f"/v1/print-requests/{a}/cancel")
    ctx.http("cancelled request", "GET", f"/v1/print-requests/{a}")
    ctx.http("cancel with a body is ignored", "POST", f"/v1/print-requests/{b}/cancel", b"not json")
    ctx.http("queue at the end", "GET", "/v1/queue")


@scenario("start_next_errors")
def start_errors(ctx):
    ctx.start()
    url = "/v1/devices/dev_mock/start-next"
    ok = {"bed_clear": True, "filament_loaded": True}
    post = lambda step, body, path=url, **kw: ctx.http(step, "POST", path, body, **kw)
    post("nothing queued", ok)
    post("unknown printer", ok, "/v1/devices/dev_nope/start-next")
    for name, body in [("bed not clear", {**ok, "bed_clear": False}), ("no filament", {**ok, "filament_loaded": False}),
                       ("neither", {"bed_clear": False, "filament_loaded": False})]:
        post(name, body)
    post("unconfirmed for an unknown printer", {**ok, "bed_clear": False}, "/v1/devices/dev_nope/start-next")
    post("missing fields", {})
    post("wrong types", {"bed_clear": "yes", "filament_loaded": True})
    post("bad json", b"{", headers={"Content-Type": "application/json"})
    post("no body", b"")
    post("no content type", json.dumps(ok).encode())
    for q in ["level_bed=yes", "level_bed=1", "level_bed=", "level_bed=true&level_bed=true", "other=1", "level_bed=false"]:
        post(f"query {q}", ok, f"{url}?{q}")
