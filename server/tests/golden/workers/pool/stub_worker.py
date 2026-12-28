#!/usr/bin/env python3
"""A worker for the pool goldens. One JSON request per line on stdin, one reply per line on stdout."""
import json
import os
import signal
import subprocess
import sys
import threading
import time

lock = threading.Lock()


def out(text):
    with lock:
        sys.stdout.write(text + "\n")
        sys.stdout.flush()


def reply(rid, **body):
    out(json.dumps({"id": rid, **body}, separators=(",", ":")))


def err_lines(n):
    for i in range(1, n + 1):
        print(f"stderr line {i}", file=sys.stderr, flush=True)


def child(pidfile):
    p = subprocess.Popen(["sleep", "30"], stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                         stderr=subprocess.DEVNULL)
    with open(pidfile, "w") as f:
        f.write(str(p.pid))


for line in sys.stdin:
    line = line.rstrip("\n")
    if not line:
        continue
    req = json.loads(line)
    rid, method, p = req["id"], req["method"], req.get("params")
    if method == "echo":
        reply(rid, result=p)
    elif method == "line":
        reply(rid, result=line)
    elif method == "sleep":
        time.sleep(p["seconds"])
        reply(rid, result="slept")
    elif method == "later":
        threading.Timer(p["seconds"], reply, (rid,), {"result": p}).start()
    elif method == "fail":
        reply(rid, error=p["message"])
    elif method == "raw":
        reply(rid, **p)
    elif method == "garbage":
        out("this is not json")
        out("")
        out('{"result": "no id"}')
        out('{"id": "text", "result": 1}')
        out('{"id": 999999, "result": "nobody waits"}')
        out("   " + json.dumps({"id": rid, "result": "after garbage"}) + "   ")
    elif method == "stderr":
        err_lines(p["lines"])
        reply(rid, result="logged")
    elif method == "crash":
        err_lines(p.get("lines", 0))
        os._exit(p.get("code", 3))
    elif method == "signal":
        os.kill(os.getpid(), signal.SIGKILL)
    elif method == "close_stdout":
        os.close(1)
        time.sleep(30)
    elif method == "spawn":
        child(p["pidfile"])
        reply(rid, result="spawned")
    elif method == "spawn_and_sleep":
        child(p["pidfile"])
        time.sleep(30)
    elif method == "spawn_and_crash":
        child(p["pidfile"])
        os._exit(3)
    else:
        reply(rid, error=f"unknown method {method}")
