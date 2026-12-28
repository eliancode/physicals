import json

from . import scenario
from .common import *


def rpc(method, params=None, id=1):
    msg = {"jsonrpc": "2.0", "method": method}
    if id != "none":
        msg["id"] = id
    if params is not None:
        msg["params"] = params
    return msg


@scenario("mcp_protocol")
def protocol(ctx):
    ctx.start()
    for v in ["2025-11-25", "2025-06-18", "2025-03-26", "2024-11-05", "1999-01-01", None, 7]:
        params = {} if v is None else {"protocolVersion": v, "capabilities": {}, "clientInfo": {"name": "t", "version": "1"}}
        ctx.mcp(f"initialize {v}", rpc("initialize", params))
    ctx.mcp("initialize without params", rpc("initialize"))
    ctx.mcp("ping", rpc("ping"))
    for i in ["a", None, 1.5, {"a": 1}, -3]:
        ctx.mcp(f"ping with id {i!r}", rpc("ping", id=i))
    ctx.mcp("ping without jsonrpc", {"method": "ping", "id": 2})
    ctx.mcp("initialized notification", rpc("notifications/initialized", id="none"))
    ctx.mcp("cancelled notification", rpc("notifications/cancelled", {"requestId": 1}, "none"))
    ctx.mcp("notification method with an id", rpc("notifications/initialized"))
    ctx.mcp("any notification", rpc("tools/call", {"name": "list_devices"}, "none"))
    ctx.mcp("unknown method", rpc("prompts/list"))
    ctx.mcp("missing method with id", {"jsonrpc": "2.0", "id": 4})
    ctx.mcp("method not a string", {"jsonrpc": "2.0", "id": 4, "method": 5})
    ctx.mcp("a response from the client", {"jsonrpc": "2.0", "result": {}})
    ctx.mcp("empty object", {})
    for name, body in [("number", b"5"), ("string", b'"x"'), ("null", b"null"), ("bad json", b"{"), ("empty", b""),
                       ("trailing", b"{} {}"), ("nan", b"NaN"), ("not utf-8", b'{"a":"\xff"}'),
                       ("deep", b"[" * 200 + b"]" * 200)]:
        ctx.http(f"body: {name}", "POST", "/mcp", body, {"Content-Type": "application/json"},
                 show={"method": "POST", "path": "/mcp", "note": name})
    ctx.mcp("batch", [rpc("ping", id=1), rpc("notifications/initialized", id="none"), rpc("nope", id=2), 7, {"id": 3}])
    ctx.mcp("batch of notifications", [rpc("notifications/initialized", id="none")])
    ctx.mcp("empty batch", [])
    ctx.mcp("nested batch", [[rpc("ping")]])
    for ctype in [None, "text/plain", "application/json; charset=utf-8", "APPLICATION/JSON", "application/jsonx",
                  "application/x-www-form-urlencoded", "multipart/form-data; boundary=x", ""]:
        headers = {} if ctype is None else {"Content-Type": ctype}
        ctx.http(f"content type {ctype}", "POST", "/mcp", json.dumps(rpc("ping")), headers)
    big = json.dumps(rpc("ping", {"pad": "x" * (2 * 1024 * 1024)})).encode()
    ctx.http("oversized", "POST", "/mcp", big, {"Content-Type": "application/json"},
             show={"method": "POST", "path": "/mcp", "note": "2 MiB body"})
    for method in ["GET", "DELETE", "PUT"]:
        ctx.http(method, method, "/mcp", headers={"Accept": "text/event-stream"})


@scenario("mcp_lists_and_resources")
def lists(ctx):
    ctx.start()
    ctx.mcp("tools/list", rpc("tools/list"))
    ctx.mcp("tools/list with a cursor", rpc("tools/list", {"cursor": "x"}))
    ctx.mcp("resources/list", rpc("resources/list"))
    ctx.mcp("resources/read", rpc("resources/read", {"uri": "ui://physical/viewer"}))
    ctx.mcp("resources/read unknown", rpc("resources/read", {"uri": "ui://physical/nope"}))
    ctx.mcp("resources/read without uri", rpc("resources/read", {}))
    ctx.mcp("resources/read without params", rpc("resources/read"))
    ctx.mcp("resources/read uri not a string", rpc("resources/read", {"uri": 1}))
    ctx.mcp("resources/templates/list", rpc("resources/templates/list"))
    for name, params in [("no params", None), ("no name", {}), ("name not a string", {"name": 3}),
                         ("unknown tool", {"name": "nope"}), ("unknown tool with args", {"name": "nope", "arguments": 4}),
                         ("arguments a string", {"name": "list_devices", "arguments": "x"}),
                         ("arguments an array", {"name": "list_devices", "arguments": []}),
                         ("arguments null", {"name": "list_devices", "arguments": None}),
                         ("params an array", [1])]:
        ctx.mcp(f"tools/call {name}", rpc("tools/call", params))


@scenario("mcp_lists_with_everything_on")
def lists_full(ctx):
    ctx.start(extra=ALL, sections='[print_log]\nenabled = true\nphotos = true\nshow_photos_to_agent = true\nagent_summary = true\nsummary_model = "haiku"')
    ctx.mcp("tools/list with summaries", rpc("tools/list"))
    ctx.mcp("resources/read with the card token", rpc("resources/read", {"uri": "ui://physical/viewer"}))
    ctx.tool("briefing with summaries and photos", "physical_briefing")


@scenario("briefing")
def briefing(ctx):
    ctx.start()
    ctx.tool("briefing", "physical_briefing")
    ctx.stop()
    ctx.start(sections='[print_log]\nenabled = true\nagent_summary = true\nfolder = "~/prints"')
    ctx.tool("briefing with summaries only", "physical_briefing")
