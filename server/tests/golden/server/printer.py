#!/usr/bin/env python3
"""A controllable printer plugin: runs the mock plugin (tests/golden/device/plugin.py) and sits between it and the server.

    printer.py <mock plugin> <control_dir>

`<control_dir>/control.json` (written by the test) changes what the server sees:
  profile: keys merged into the `profile` result
  status:  keys merged over every status (result and event). A new `status` is pushed to the server at once
  fail:    {method: {"kind": .., "message": ..}} answer with this error instead of asking the mock
  hang:    [method] never answer
  exit:    [method] exit the process
Every request except `status` is appended to `<control_dir>/requests.log` (upload data as a hash).
"""
import base64, hashlib, json, os, subprocess, sys, threading, time

mock, ctl = sys.argv[1], sys.argv[2]
command = [sys.executable, "-I", mock, os.devnull, "mock"] if mock.endswith(".py") else [mock]
child = subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True, bufsize=1)
lock = threading.RLock()
pending = {}
last_status = None
INTERNAL = 1 << 40


def control():
    try:
        with open(os.path.join(ctl, "control.json")) as f:
            return json.load(f)
    except (OSError, ValueError):
        return {}


def out(value):
    with lock:
        try:
            sys.stdout.write(json.dumps(value, separators=(",", ":")) + "\n")
            sys.stdout.flush()
        except OSError:
            os._exit(0)


def to_child(value):
    with lock:
        child.stdin.write(json.dumps(value) + "\n")
        child.stdin.flush()


def merged(status):
    global last_status
    last_status = dict(status)
    return {**status, **control().get("status", {})}


def read_child():
    for line in child.stdout:
        msg = json.loads(line)
        if msg.get("event") == "status":
            msg["status"] = merged(msg["status"])
            out(msg)
            continue
        if msg.get("id", 0) >= INTERNAL:
            continue
        method = pending.pop(msg.get("id"), None)
        if msg.get("ok") and method == "status":
            msg["result"] = merged(msg["result"])
        if msg.get("ok") and method == "profile":
            msg["result"] = {**msg["result"], **control().get("profile", {})}
        out(msg)
    os._exit(child.wait())


def watch():
    seen = control().get("status", {})
    n = INTERNAL
    while True:
        time.sleep(0.05)
        now = control().get("status", {})
        if now == seen or last_status is None:
            continue
        seen = now
        # A job the test says is over is over for the mock too, so it takes the next one.
        if now.get("state") in ("idle", "finished", "error"):
            n += 1
            to_child({"id": n, "method": "stop", "params": {}})
            time.sleep(0.05)
        base = dict(last_status)
        if now.get("state") in ("idle", "finished", "error"):
            base.update(state="idle", job_file=None, progress=None)
        out({"event": "status", "status": {**base, **now}})


def log(method, params):
    params = dict(params)
    if "data_b64" in params:
        data = base64.b64decode(params.pop("data_b64"))
        params["data_sha256"] = hashlib.sha256(data).hexdigest()
    with open(os.path.join(ctl, "requests.log"), "a") as f:
        f.write(json.dumps({"method": method, "params": params}, sort_keys=True) + "\n")


threading.Thread(target=read_child, daemon=True).start()
threading.Thread(target=watch, daemon=True).start()
for line in sys.stdin:
    req = json.loads(line)
    method = req.get("method")
    c = control()
    if method != "status":
        log(method, req.get("params", {}))
    if method in c.get("exit", []):
        os._exit(3)
    if method in c.get("hang", []):
        continue
    if method in c.get("fail", {}):
        out({"id": req["id"], "ok": False, "error": c["fail"][method]})
        continue
    pending[req["id"]] = method
    to_child(req)
child.kill()
