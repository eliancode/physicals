#!/usr/bin/env python3
"""A device plugin for tests: the protocol of `server/docs/device-plugin-protocol.md`, well or badly behaved.

    python3 -I plugin.py LOGFILE MODE [ARG ...]
    python3 -I plugin.py LOGFILE tee COMMAND [ARG ...]     run another plugin and log both directions

LOGFILE gets one JSON object per line: {"t": unix seconds, "pid", "ev": "start"|"in"|"out"|"note"|"exit", ...}.

MODE `mock` is a simple working printer. Every other mode is `mock`
with one fault (see `handle`). Python 3 standard library only.
"""
import base64
import json
import os
import stat
import subprocess
import sys
import threading
import time

log_path = sys.argv[1]
mode = sys.argv[2]
args = sys.argv[3:]
log_lock = threading.Lock()


def log(ev, **kw):
    with log_lock, open(log_path, "a") as f:
        f.write(json.dumps({"t": time.time(), "pid": os.getpid(), "ev": ev, **kw}) + "\n")


def shown(data):
    """A log field for one line of the protocol: the text, or its length when it is large."""
    if len(data) > 4096:
        return {"len": len(data), "starts": data[:80].decode("utf-8", "replace")}
    try:
        return {"line": data.decode("utf-8")}
    except UnicodeDecodeError:
        return {"hex": data.hex()}


def emit(data):
    log("out", **shown(data))
    try:
        sys.stdout.buffer.write(data + b"\n")
        sys.stdout.buffer.flush()
    except (BrokenPipeError, ValueError):
        os._exit(0)


def send(value):
    emit(json.dumps(value, separators=(",", ":"), ensure_ascii=False).encode())


def tee():
    child = subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE)

    def forward_out():
        for line in child.stdout:
            emit(line.rstrip(b"\n"))
        os._exit(child.wait())

    t = threading.Thread(target=forward_out)
    t.start()
    for line in sys.stdin.buffer:
        log("in", **shown(line.rstrip(b"\n")))
        try:
            child.stdin.write(line)
            child.stdin.flush()
        except BrokenPipeError:
            break
    child.stdin.close()
    t.join()


class Printer:
    state = "idle"
    job_file = None
    last_upload = None
    crash_on = None
    hang_on = None

    def __init__(self):
        self.files = {}

    def status(self):
        message = f"pid={os.getpid()}"
        if self.last_upload:
            message += " " + self.last_upload
        return {"state": self.state, "progress": 0.0 if self.job_file else None, "job_file": self.job_file,
                "nozzle_c": 25.0, "bed_c": 25.0, "message": message}


printer = Printer()


def ok(ident, result):
    send({"id": ident, "ok": True, "result": result})


def err(ident, kind, message):
    send({"id": ident, "ok": False, "error": {"kind": kind, "message": message}})


INFO = {"model": "Mock Printer", "protocol": 1}
PROFILE = {"bed_mm": [180.0, 180.0, 150.0], "nozzle_mm": 0.4, "preset_family": "mock", "materials": ["PLA"]}


def mock(ident, method, params):
    if method == "info":
        config = params.get("config") or {}
        printer.crash_on = config.get("crash_on_upload")
        printer.hang_on = config.get("hang_on_upload")
        ok(ident, INFO)
    elif method == "profile":
        ok(ident, PROFILE)
    elif method == "status":
        ok(ident, printer.status())
    elif method == "upload":
        name = params.get("file_name", "")
        if name == printer.crash_on:
            os._exit(3)
        if name == printer.hang_on:
            time.sleep(3600)
        expected = params.get("size", 0)
        if "path" in params:
            try:
                st = os.stat(params["path"])
                got, via = st.st_size, "path"
                log("note", temp_file_mode=oct(stat.S_IMODE(st.st_mode)), temp_file_size=st.st_size)
            except OSError as e:
                return err(ident, "other", f"cannot read {params['path']}: {e}")
        elif "data_b64" in params:
            got, via = len(base64.b64decode(params["data_b64"])), "inline"
        else:
            return err(ident, "other", "upload has neither path nor data_b64")
        if got != expected:
            return err(ident, "other", f"size mismatch: {got} != {expected}")
        printer.files[name] = got
        printer.last_upload = f"uploaded {name} via {via} ({got} bytes)"
        ok(ident, {})
    elif method == "start":
        name = params.get("file_name", "")
        if name not in printer.files:
            err(ident, "refused", f"{name} was not uploaded")
        elif printer.state not in ("idle", "finished"):
            err(ident, "refused", "printer is busy")
        else:
            printer.state, printer.job_file = "printing", name
            ok(ident, {})
            send({"event": "status", "status": printer.status()})
    elif method in ("pause", "resume", "stop"):
        moves = {("pause", "printing"): "paused", ("resume", "paused"): "printing",
                 ("stop", "printing"): "idle", ("stop", "paused"): "idle"}
        state = moves.get((method, printer.state))
        if state is None:
            return err(ident, "refused", f"cannot {method} while {printer.state}")
        printer.state = state
        if state == "idle":
            printer.job_file = None
        ok(ident, {})
        send({"event": "status", "status": printer.status()})
    else:
        err(ident, "unsupported", f"unknown method {method}")


def starts():
    """How many times this plugin was started so far (this one included)."""
    with open(log_path) as f:
        return sum(1 for line in f if '"ev": "start"' in line)


held = []


def handle(ident, method, params):
    if mode == "mock":
        pass
    elif mode == "garbage":            # junk around every answer, and every answer twice
        for junk in [b"hello", b"[1]", b'{"nothing":1}', b'{"event":"status"}', b'{"event":"status","status":{}}',
                     b"", b"   ", b'{"event":"log","text":"hi"}', b'{"event":7,"id":%d,"ok":true}' % ident,
                     b'{"id":999,"ok":true,"result":{}}', b'{"id":"%d","ok":true,"result":{}}' % ident,
                     b'{"id":%d.0,"ok":true,"result":{}}' % ident]:
            emit(junk)
        mock(ident, method, params)
        return mock(ident, method, params)
    elif mode == "oversized":          # a 10 MB junk line, then an answer with a 10 MB field
        emit(b"x" * 10_000_000)
        if method == "status":
            return ok(ident, {"state": "idle", "message": "y" * 10_000_000})
    elif mode == "non_utf8" and method == "status":
        emit(b"\xff\xfe")
    elif mode == "crlf":
        result = {"info": INFO, "profile": PROFILE}.get(method, printer.status())
        return emit(json.dumps({"id": ident, "ok": True, "result": result}).encode() + b"\r")
    elif mode == "info" and method == "info":            # ARG: the whole response body after "id", as JSON
        return send({"id": ident, **json.loads(args[0])})
    elif mode == "profile" and method == "profile":
        return send({"id": ident, **json.loads(args[0])})
    elif mode == "status" and method in ("status", "pause"):   # ARGs: one response body per call, last repeats
        n = getattr(handle, "n", 0)
        handle.n = n + 1
        return send({"id": ident, **json.loads(args[min(n, len(args) - 1)])})
    elif mode == "events" and method == "status":        # ARGs: raw lines to send before the answer
        for line in args:
            emit(line.encode())
    elif mode == "early_events" and method == "info":
        send({"event": "status", "status": {"state": "busy", "message": "before info"}})
    elif mode == "slow" and method == args[0]:           # ARGs: method, milliseconds
        time.sleep(int(args[1]) / 1000)
    elif mode == "never" and method == args[0]:
        return
    elif mode == "exit_on" and method == args[0]:
        os._exit(int(args[1]) if len(args) > 1 else 3)
    elif mode == "close_stdout" and method == "status":
        log("note", text="closing stdout, staying alive")
        sys.stdout.flush()
        os.close(1)
        time.sleep(3600)
    elif mode == "out_of_order" and method in ("status", "pause"):
        held.append((ident, method, params))
        if len(held) == 2:
            for request in reversed(held):
                mock(*request)
            held.clear()
        return
    elif mode == "crash_loop":                           # dies right after the last handshake request
        mock(ident, method, params)
        if method == ("profile" if starts() == 1 else "status"):
            os._exit(3)
        return
    elif mode == "fail_handshake":                       # ARG n: start 1 works, the next n die at `info`
        if method == "info" and 1 < starts() <= 1 + int(args[0]):
            os._exit(3)
        if method == "pause":
            os._exit(3)
    elif mode == "env" and method == "info":
        return ok(ident, {"model": f"{os.environ.get('GOLDEN_ENV')} in {os.path.basename(os.getcwd())}"})
    mock(ident, method, params)


def main():
    log("start", mode=mode)
    if mode == "tee":
        return tee()
    if mode == "no_read_after_handshake":
        for _ in range(2):
            line = sys.stdin.buffer.readline()
            log("in", **shown(line.rstrip(b"\n")))
            request = json.loads(line)
            mock(request["id"], request["method"], request["params"])
        time.sleep(3600)
    print("plugin log line on stderr", file=sys.stderr, flush=True)
    while True:
        line = sys.stdin.buffer.readline()
        if not line:
            break
        log("in", **shown(line.rstrip(b"\n")))
        try:
            request = json.loads(line)
        except ValueError:
            print("bad request line", file=sys.stderr)
            continue
        handle(request["id"], request["method"], request["params"])
    log("exit", reason="stdin closed")


if __name__ == "__main__":
    main()
