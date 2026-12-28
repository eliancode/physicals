import json
import signal

from harness import WebSocket
from . import scenario
from .common import *


def take(ctx, ws, step, n, timeout=15):
    """Record the next n messages; heartbeat pings are left out (they depend on the clock)."""
    frames = []
    while len(frames) < n:
        kind, data = ws.frame(timeout)
        if kind == "ping":
            continue
        frames.append({"frame": kind, "data": {"$json": json.loads(data)} if kind == "text" else data})
        if kind in ("close", "eof", "timeout"):
            break
    # Status ticks and log rows travel on separate channels, so how they interleave is chance. Put ticks first; the
    # order within each kind is kept and checked.
    frames.sort(key=lambda f: 2 if f["frame"] != "text" else 0 if f["data"]["$json"].get("type") == "device_status" else 1)
    ctx.record(step, "ws", frames=frames)


def open_ws(ctx, step, path, **kw):
    ws = WebSocket(ctx, path, **kw)
    ctx.record(step, "ws-open", path=path, status=ws.status, headers=ws.headers, accept_ok=ws.accept_ok)
    return ws


@scenario("stream_replay_and_live")
def replay(ctx):
    ctx.start()
    a = add_spool(ctx)
    file(ctx)
    ws = open_ws(ctx, "open", "/v1/stream?after=0")
    take(ctx, ws, "replay from the start", 5)
    later = open_ws(ctx, "open after 3", "/v1/stream?after=3")
    take(ctx, later, "replay from 3", 2)
    head = ctx.get_json("/health")["event_seq"]
    tail = open_ws(ctx, "open at the head", f"/v1/stream?after={head}")
    beyond = open_ws(ctx, "open beyond the head", "/v1/stream?after=1000")
    dflt = open_ws(ctx, "no after", "/v1/stream")
    take(ctx, dflt, "no after replays everything", 5)
    load(ctx, a)
    take(ctx, ws, "live row", 1)
    take(ctx, tail, "live row at the head", 1)
    take(ctx, beyond, "nothing before after", 1, 0.5)
    tail.send(9, b"hello")
    take(ctx, tail, "pong", 1)
    tail.send(1, b"ignored")
    tail.send(2, b"ignored")
    ctx.printer(status={"state": "printing", "progress": 0.25})
    take(ctx, tail, "device status tick and the logged state change", 2)
    ctx.printer(status={"state": "printing", "progress": 0.5})
    take(ctx, tail, "a tick without a state change", 1)
    ws.close()
    take(ctx, later, "the other stream got it all too", 4)
    later.send(8, b"\x03\xe8bye")
    take(ctx, later, "server answers a close", 1)
    # The Rust server may exit before a stream has sent its close frame. A half-sent request holds the shutdown open
    # until both streams are read, so the check does not depend on that race.
    pending = ctx.connect()
    pending.sendall((f"POST /mcp HTTP/1.1\r\nHost: 127.0.0.1:{ctx.port}\r\nContent-Type: application/json\r\n"
                     "Content-Length: 10\r\nExpect: 100-continue\r\n\r\n").encode())
    assert pending.recv(100).startswith(b"HTTP/1.1 100")  # the server is now waiting for the body
    ctx.proc.send_signal(signal.SIGTERM)
    take(ctx, tail, "shutdown closes with 1001", 3)
    take(ctx, dflt, "shutdown, the other one", 8)
    pending.close()
    ctx.record("server exits", "stop", exit=ctx.stop())


@scenario("stream_errors")
def errors(ctx):
    ctx.start()
    for q in ["after=-1", "after=abc", "after=", "after=1.5", "after=99999999999999999999", "after=1&after=2"]:
        ws = open_ws(ctx, f"upgrade with {q}", f"/v1/stream?{q}")
        ws.close()
        ctx.http(f"plain GET with {q}", "GET", f"/v1/stream?{q}")
    ctx.http("plain GET", "GET", "/v1/stream")
    ctx.http("upgrade without a key", "GET", "/v1/stream", headers={"Upgrade": "websocket", "Connection": "Upgrade"})
    open_ws(ctx, "old version", "/v1/stream", headers={"Sec-WebSocket-Version": "8"}).close()
    open_ws(ctx, "other upgrade", "/v1/stream", headers={"Upgrade": "h2c"}).close()
    ctx.http("POST", "POST", "/v1/stream")


@scenario("stream_unknown_rows_skipped")
def unknown(ctx):
    import sqlite3
    ctx.start()
    add_spool(ctx)
    ctx.stop()
    db = sqlite3.connect(ctx.path("data/events.sqlite"))
    table = db.execute("select sql from sqlite_master where type in ('table','index') order by name").fetchall()
    ctx.record("event log schema", "sqlite", schema=[r[0] for r in table if r[0]])
    columns = [r[1] for r in db.execute("pragma table_info(events)")]
    last = dict(zip(columns, db.execute("select * from events order by seq desc limit 1").fetchone()))
    for key in columns:
        if key == "seq":
            last[key] += 1
        elif key in ("type", "type_name"):
            last[key] = "from_the_future"
        elif key in ("data", "body", "payload"):
            last[key] = '{"type":"from_the_future","x":1}'
    db.execute(f"insert into events ({','.join(columns)}) values ({','.join('?' * len(columns))})", [last[c] for c in columns])
    db.commit()
    db.close()
    ctx.start()
    ws = open_ws(ctx, "open", "/v1/stream?after=0")
    take(ctx, ws, "the unknown row is not sent", 5)
    ws.close()
    ctx.http("health counts it", "GET", "/health")
