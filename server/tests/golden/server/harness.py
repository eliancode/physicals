"""Starts a server under test in a throwaway world, sends requests and collects a normalised transcript."""
import base64
import datetime
import hashlib
import json
import os
import re
import shutil
import signal
import socket
import struct
import subprocess
import tempfile
import threading
import time

HERE = os.path.dirname(os.path.realpath(__file__))
SERVER_DIR = os.path.normpath(os.path.join(HERE, "../../.."))
FORBIDDEN_PORT = 7878
ID_RE = re.compile(r"(?<![A-Za-z0-9])(preq|spool|fb|obs|run)_(?:[0-9a-f]{32}|[0-9a-f]{12})(?![A-Za-z0-9])")
# The queue card's token, and the workbench version: a hash of a page that holds this run's port.
SECRET_RE = re.compile(r"""(?P<before>\bTOKEN = '|\bversion: \\?')(?P<hex>[0-9a-f]{64})""")
RFC3339_RE = re.compile(r"\d{4}-\d\d-\d\dT\d\d:\d\d(?::\d\d)?(?:\.\d+)?(?:Z|[+-]\d\d:\d\d)")
DATETIME_RE = re.compile(r"\d{4}-\d\d-\d\d[ _]\d\d[:h-]?\d\d")


class StepError(Exception):
    pass


def free_port():
    while True:
        with socket.socket() as s:
            s.bind(("127.0.0.1", 0))
            port = s.getsockname()[1]
        if port != FORBIDDEN_PORT:
            return port


def near_today(text):
    try:
        day = datetime.date.fromisoformat(text[:10])
    except ValueError:
        return False
    return abs((day - datetime.date.today()).days) <= 3


def parse_json(text):
    """JSON with floats kept as written, so `1.0` and `1`, or `1.23` and `1.2300000190734863`, differ."""
    return json.loads(text, parse_float=lambda s: "f:" + s)


def deep_json(value):
    """Open JSON carried inside strings (MCP `text` content, request bodies), so ids and order do not matter."""
    if isinstance(value, dict):
        return {k: deep_json(v) for k, v in value.items()}
    if isinstance(value, list):
        return [deep_json(v) for v in value]
    if isinstance(value, str) and value[:1] in "{[" and value[-1:] in "}]":
        try:
            return {"$json": deep_json(parse_json(value))}
        except ValueError:
            pass
    return value


class Response:
    def __init__(self, status, headers, body):
        self.status, self.headers, self.body = status, headers, body

    @property
    def json(self):
        try:
            return json.loads(self.body)
        except ValueError:
            return None


class Ctx:
    def __init__(self, binary, plugin, blobs, keep=False, c=False):
        self.c = c
        self.binary, self.plugin = os.path.abspath(binary), os.path.abspath(plugin)
        self.blob_store = blobs
        self.keep = keep
        self.tmp = os.path.realpath(tempfile.mkdtemp(prefix="golden-"))
        self.port = free_port()
        self.entries = []
        self.proc = None
        self.ids = {}
        self.literals = []
        self.version = None
        for d in ("home", "xdg", "data", "project", "bin", "ctl", "tmp", "outside"):
            os.makedirs(self.path(d))
        for name in ("notify-send", "systemctl", "tailscale"):
            os.symlink(os.path.join(HERE, "stubs", name), self.path("bin", name))
        os.symlink(shutil.which("python3"), self.path("bin", "python3"))
        out = subprocess.run([self.binary, "--version"], capture_output=True, text=True, env=self.env())
        self.version = out.stdout.split()[-1] if out.stdout.split() else None

    def path(self, *parts):
        return os.path.join(self.tmp, *parts)

    def part(self, name):
        """A CAD source: build123d Python for the Rust server, C for the C server."""
        return name[:-3] + ".c" if self.c and name.endswith(".py") else name

    def env(self, extra=None):
        # Built from nothing: no session bus, no display, no real HOME, only the fake programs on PATH.
        env = {"HOME": self.path("home"), "XDG_CONFIG_HOME": self.path("xdg"), "PATH": self.path("bin"),
               "TMPDIR": self.path("tmp"), "TZ": "UTC", "LANG": "C.UTF-8", "RUST_LOG": "error",
               "PYTHONDONTWRITEBYTECODE": "1"}
        env.update(extra or {})
        return env

    def write(self, rel, text, mode=None):
        p = self.path(rel)
        os.makedirs(os.path.dirname(p), exist_ok=True)
        with open(p, "wb") as f:
            f.write(text.encode() if isinstance(text, str) else text)
        if mode:
            os.chmod(p, mode)
        return p

    def read(self, rel):
        try:
            with open(self.path(rel), "rb") as f:
                return f.read()
        except OSError:
            return b""

    # ---- configuration and the server process

    def config(self, mode="plan", extra=(), printer=True, top="", sections="", listen=True, plugin_opts="",
               device_config="", name="Mock"):
        lines = []
        if listen:
            lines.append(f'listen = "127.0.0.1:{self.port}"')
        lines += [f'data_dir = "{self.path("data")}"', f'roots = ["{self.path("project")}"]', top,
                  "[permissions]", f'mode = "{mode}"', f"extra = {json.dumps(list(extra))}",
                  "[slicer]", f'orca_path = "{HERE}/stubs/orca"',
                  "[cad]", *([f'program = "{HERE}/stubs/physical-cad"'] if self.c else
                             [f'python = "{HERE}/stubs/cad.py"', f'script = "{HERE}/stubs/cad.py"'])]
        lines.append(sections)
        if printer:
            command = [shutil.which("python3"), os.path.join(HERE, "printer.py"), self.plugin, self.path("ctl")]
            lines += ["[[plugins]]", 'id = "mock"', f"command = {json.dumps(command)}", plugin_opts,
                      "[[devices]]", 'id = "dev_mock"', f'name = "{name}"', 'driver = "mock"',
                      "[devices.config]", device_config]
        return self.write("server.toml", "\n".join(lines) + "\n")

    def printer(self, **control):
        """Replace what the printer plugin is told to pretend."""
        self.write("ctl/control.new", json.dumps(control))
        os.replace(self.path("ctl", "control.new"), self.path("ctl", "control.json"))

    def start(self, config=None, args=(), env=None, ready=True, devices=True, **kw):
        config = config or self.config(**kw)
        self.log = open(self.path("server.log"), "ab")
        self.proc = subprocess.Popen([self.binary, "run", "--config", config, *args], env=self.env(env),
                                     stdin=subprocess.DEVNULL, stdout=self.log, stderr=subprocess.STDOUT, cwd=self.tmp)
        if not ready:
            return
        deadline = time.time() + 20
        last = None
        while time.time() < deadline:
            if self.proc.poll() is not None:
                raise StepError("the server exited at start:\n" + self.read("server.log").decode(errors="replace")[-2000:])
            try:
                health = self.request("GET", "/health").json
                # server_started, and the printer's first state once one is configured
                if health and (not devices or health["event_seq"] >= 2):
                    return
                last = health
            except (OSError, StepError, KeyError, TypeError, ValueError) as e:
                last = repr(e)
            time.sleep(0.05)
        raise StepError(f"the server did not become ready (last answer: {last})")

    def stop(self, sig=signal.SIGTERM):
        if not self.proc:
            return None
        if self.proc.poll() is None:
            self.proc.send_signal(sig)
        try:
            code = self.proc.wait(timeout=15)
        except subprocess.TimeoutExpired:
            self.proc.kill()
            code = "did not stop"
        self.proc = None
        self.log.close()
        return code

    def close(self):
        self.stop(signal.SIGKILL)
        if not self.keep:
            shutil.rmtree(self.tmp, ignore_errors=True)

    # ---- transport

    def connect(self, host="127.0.0.1"):
        assert self.port != FORBIDDEN_PORT
        return socket.create_connection((host, self.port), timeout=30)

    def request(self, method, path, body=None, headers=None, host="127.0.0.1", raw=None):
        sock = self.connect(host)
        if raw is None:
            head = {"Host": f"127.0.0.1:{self.port}", "Connection": "close"}
            if body is not None:
                head["Content-Length"] = str(len(body))
            head.update(headers or {})
            raw = (f"{method} {path} HTTP/1.1\r\n" + "".join(f"{k}: {v}\r\n" for k, v in head.items() if v is not None)
                   + "\r\n").encode() + (body or b"")

        def send():
            try:
                sock.sendall(raw)
            except OSError:
                pass  # the server may answer and close before a large body is through

        sender = threading.Thread(target=send)
        sender.start()
        data = b""
        try:
            while True:
                if b"\r\n\r\n" in data:
                    head_end = data.index(b"\r\n\r\n") + 4
                    m = re.search(rb"(?im)^content-length:\s*(\d+)", data[:head_end])
                    status = data.split(b" ", 2)[1]
                    if method == "HEAD" or status in (b"204", b"304") or (m and len(data) >= head_end + int(m[1])):
                        break
                chunk = sock.recv(65536)
                if not chunk:
                    break
                data += chunk
        except ConnectionError:
            pass
        finally:
            sender.join()
            sock.close()
        if b"\r\n\r\n" not in data:
            return Response(0, {}, data)
        head, rest = data.split(b"\r\n\r\n", 1)
        lines = head.decode("latin-1").split("\r\n")
        got = {}
        for line in lines[1:]:
            k, _, v = line.partition(":")
            k, v = k.lower(), v.strip()
            got[k] = got[k] + ", " + v if k in got else v
        if got.get("transfer-encoding") == "chunked":
            body_out = b""
            while rest:
                size, _, rest = rest.partition(b"\r\n")
                n = int(size.split(b";")[0] or b"0", 16)
                if n == 0:
                    break
                body_out, rest = body_out + rest[:n], rest[n + 2:]
            rest = body_out
        return Response(int(lines[0].split()[1]), got, rest)

    # ---- recording

    def record(self, step, kind, **data):
        self.entries.append(self.normalise({"step": step, "kind": kind, **data}))

    def http(self, step, method, path, body=None, headers=None, raw=None, host="127.0.0.1", show=None):
        headers = dict(headers or {})
        if isinstance(body, (dict, list)):
            body = json.dumps(body).encode()
            headers.setdefault("Content-Type", "application/json")
        elif isinstance(body, str):
            body = body.encode()
        r = self.request(method, path, body, headers, host, raw)
        request = {"method": method, "path": path}
        if headers:
            request["headers"] = headers
        if body is not None:
            request["body"] = self.body_view(body, "")
        if raw is not None:
            request["raw"] = self.body_view(raw, "")
        if show is not None:
            request = show
        response = {"status": r.status,
                    "headers": {k: v for k, v in r.headers.items() if k not in ("date", "content-length")}}
        response["body"] = self.body_view(r.body, r.headers.get("content-type", ""))
        if method != "HEAD" and "content-length" in r.headers and r.status != 304:
            response["length_matches"] = int(r.headers["content-length"]) == len(r.body)
        self.record(step, "http", request=request, response=response)
        return r

    def body_view(self, body, ctype):
        if not body:
            return None
        if len(body) > 100_000 and "json" not in ctype:
            return {"bytes": len(body), "sha256": hashlib.sha256(body).hexdigest()}
        try:
            text = body.decode()
        except UnicodeDecodeError:
            return {"bytes": len(body), "sha256": hashlib.sha256(body).hexdigest()}
        if text[:1] in "{[":
            try:
                return {"json": deep_json(parse_json(text))}
            except ValueError:
                pass
        return {"text": text}

    def mcp_raw(self, message, ctype="application/json"):
        body = message if isinstance(message, (bytes, str)) else json.dumps(message)
        return (body.encode() if isinstance(body, str) else body), {"Content-Type": ctype}

    def mcp(self, step, message, ctype="application/json"):
        body, headers = self.mcp_raw(message, ctype)
        return self.http(step, "POST", "/mcp", body, headers)

    def tool(self, step, name, args=None, silent=False):
        """Call a tool; return its structuredContent, or the text of a refusal."""
        msg = {"jsonrpc": "2.0", "id": 1, "method": "tools/call", "params": {"name": name}}
        if args is not None:
            if name == "cad_build" and isinstance(args, dict) and isinstance(args.get("source"), str):
                args = {**args, "source": self.part(args["source"])}
            msg["params"]["arguments"] = args
        if silent:
            r = self.request("POST", "/mcp", *self.mcp_raw(msg))
        else:
            r = self.mcp(step, msg)
        result = (r.json or {}).get("result")
        if result is None:
            return r.json
        return result.get("structuredContent", result["content"][0]["text"])

    def wait(self, what, check, timeout=30):
        deadline = time.time() + timeout
        last = None
        while time.time() < deadline:
            try:
                value = check()
                if value:
                    return value
            except (KeyError, TypeError, IndexError, OSError) as e:
                last = e
            time.sleep(0.1)
        raise StepError(f"timed out waiting for {what} ({last!r})")

    def get_json(self, path):
        return self.request("GET", path).json

    def wait_request(self, rid, state, timeout=30):
        return self.wait(f"request {state}", lambda: self.get_json(f"/v1/print-requests/{rid}")["state"] == state, timeout)

    def wait_device(self, state):
        """Wait until the printer says `state` and the change is in the event log: the server logs it a moment later."""
        def logged():
            states = [r["event"]["status"]["state"] for r in self.events() if r["event"]["type"] == "device_state_changed"]
            return states[-1] == state
        return self.wait(f"printer {state}",
                         lambda: self.get_json("/v1/devices/dev_mock/status")["state"] == state and logged())

    def wait_events(self, predicate, what, timeout=30):
        return self.wait(what, lambda: predicate(self.events()), timeout)

    def events(self):
        ws = WebSocket(self, "/v1/stream?after=0")
        head = self.get_json("/health")["event_seq"]
        rows = []
        while not rows or rows[-1]["seq"] < head:
            frame = ws.frame()
            if frame[0] != "text":
                break
            msg = json.loads(frame[1])
            if msg["type"] == "event":
                rows.append(msg["event"])
        ws.close()
        return rows

    def log_of(self, step, rel, clear=False):
        """Record a JSON-lines log a stub wrote."""
        lines = [deep_json(parse_json(l)) for l in self.read(rel).decode().splitlines()]
        self.record(step, "log", file=rel, lines=lines)
        if clear and os.path.exists(self.path(rel)):
            os.remove(self.path(rel))

    def cli(self, step, args, env=None, cwd=None, stdout=True):
        argv = [a.replace("@", self.tmp + "/", 1) if a.startswith("@") else a for a in args]
        if argv[:1] == ["health"]:
            guard(argv, self)
        try:
            p = subprocess.run([self.binary, *argv], env=self.env(env), cwd=cwd or self.tmp, capture_output=True,
                               timeout=30, stdin=subprocess.DEVNULL)
        except subprocess.TimeoutExpired as e:
            raise StepError(f"`{step}`: {' '.join(args)} did not exit; it printed {e.stdout!r} {e.stderr!r}") from None
        out = p.stdout.decode(errors="replace")
        entry = {"argv": args, "exit": p.returncode, "stderr": p.stderr.decode(errors="replace")}
        if stdout:
            entry["stdout"] = deep_json(out.strip()) if out.strip()[:1] in "{[" else out
        if env:
            entry["env"] = env
        self.record(step, "cli", **entry)
        return p

    # ---- normalisation

    def placeholder(self, m):
        full = m.group(0)
        if full not in self.ids:
            kind = m.group(1)
            n = sum(1 for v in self.ids.values() if v.startswith(f"<{kind}-")) + 1
            self.ids[full] = f"<{kind}-{n}>"
        return self.ids[full]

    def text(self, s):
        for literal, name in self.literals:
            s = s.replace(literal, name)
        s = s.replace(HERE, "<GOLDEN>").replace(self.plugin, "<PLUGIN>").replace(self.tmp, "<TMP>")
        if "/crates/physical-server/" in s:  # the guard matters: `re` holds the GIL, and a card page is 200 kB
            s = re.sub(r"(?<![^\s\"'`=(:])/[^\s\"'`]*?/crates/physical-server/\.\./\.\./workers", "<CHECKOUT>/workers", s)
        if self.c:  # without `[cad] program` it is the one beside the binary, wherever that was built
            s = s.replace(os.path.join(os.path.dirname(os.path.realpath(self.binary)), "physical-cad"), "<BIN>/physical-cad")
        s = s.replace(SERVER_DIR, "<CHECKOUT>")
        s = s.replace(f"127.0.0.1:{self.port}", "127.0.0.1:<PORT>").replace(f"127.0.0.2:{self.port}", "127.0.0.2:<PORT>")
        s = ID_RE.sub(self.placeholder, s)
        s = SECRET_RE.sub(lambda m: m["before"] + ("<CARD_TOKEN>" if "TOKEN" in m["before"] else "<APP_VERSION>"), s)
        s = RFC3339_RE.sub(lambda m: "<TIME>" if near_today(m[0]) else m[0], s)
        s = DATETIME_RE.sub(lambda m: "<DATETIME>" if near_today(m[0]) else m[0], s)
        s = re.sub(r"\bpid=\d+", "pid=<PID>", s)
        s = re.sub(r"\bslice-\d+-(\d+)-\d+", r"slice-<PID>-\1-<NANOS>", s)
        s = re.sub(r"<TMP>/tmp/(\.tmp|physical-cad-)\w+", "<TMP>/tmp/<SCRATCH>", s)
        s = re.sub(r"\.physical-[0-9a-f]{32}\.tmp", ".physical-<HEX>.tmp", s)
        s = re.sub(r"physical-upload-\w+", "physical-upload-<X>", s)
        s = re.sub(r"\d+\.\d GiB", "<N> GiB", s)
        s = re.sub(r"\bup (\d+[dhm] \d+[hms])", "up <UPTIME>", s)
        if self.version:
            s = re.sub(rf"(\bv|physical-server ){re.escape(self.version)}\b", r"\1<VERSION>", s)
        return s

    def normalise(self, value, key=None):
        if isinstance(value, dict):
            return {self.text(k): self.normalise(v, k) for k, v in sorted(value.items(), key=lambda kv: ID_RE.sub("~", kv[0]))}
        if isinstance(value, list):
            return [self.normalise(v, key) for v in value]
        if key == "uptime_s" and isinstance(value, int):
            return "<UPTIME>"
        if key == "duration_s" and value is not None:
            return "<DURATION>"
        if key == "disk_free_bytes" and isinstance(value, int):
            return "<DISK>"
        if key in ("server_version", "version") and value == self.version:
            return "<VERSION>"
        if key == "version" and isinstance(value, str) and re.fullmatch("[0-9a-f]{64}", value):
            return "<APP_VERSION>"
        if isinstance(value, str):
            return self.text(value)
        if isinstance(value, int) and not isinstance(value, bool) and 1_600_000_000_000 < value < 4_000_000_000_000:
            return "<TS>"
        return value


def guard(argv, ctx):
    """`health` without an address of ours would ask the real server on port 7878."""
    if "--url" in argv[:-1]:
        url = argv[argv.index("--url") + 1]
        ok = f":{FORBIDDEN_PORT}" not in url
    else:
        ok = "--help" in argv or argv[-1] == "--url"
        if "--config" in argv:
            with open(argv[argv.index("--config") + 1]) as f:
                ok = f"127.0.0.1:{ctx.port}" in f.read()
    if not ok:
        raise StepError(f"refusing to run {argv}: it could reach the real server")


class WebSocket:
    """Just enough of RFC 6455 for the stream."""

    def __init__(self, ctx, path, headers=None):
        self.sock = ctx.connect()
        key = base64.b64encode(os.urandom(16)).decode()
        head = {"Host": f"127.0.0.1:{ctx.port}", "Upgrade": "websocket", "Connection": "Upgrade",
                "Sec-WebSocket-Key": key, "Sec-WebSocket-Version": "13", **(headers or {})}
        self.sock.sendall((f"GET {path} HTTP/1.1\r\n" + "".join(f"{k}: {v}\r\n" for k, v in head.items()) + "\r\n").encode())
        self.buf = b""
        while b"\r\n\r\n" not in self.buf:
            chunk = self.sock.recv(4096)
            if not chunk:
                break
            self.buf += chunk
        top, _, self.buf = self.buf.partition(b"\r\n\r\n")
        lines = top.decode().split("\r\n")
        self.status = int(lines[0].split()[1])
        self.headers = {l.split(":")[0].lower(): l.split(":", 1)[1].strip() for l in lines[1:]}
        want = base64.b64encode(hashlib.sha1((key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11").encode()).digest()).decode()
        self.accept_ok = self.headers.pop("sec-websocket-accept", None) == want
        self.headers.pop("date", None)

    def need(self, n):
        while len(self.buf) < n:
            chunk = self.sock.recv(65536)
            if not chunk:
                raise EOFError
            self.buf += chunk
        out, self.buf = self.buf[:n], self.buf[n:]
        return out

    def frame(self, timeout=15):
        self.sock.settimeout(timeout)
        try:
            b0, b1 = self.need(2)
            n = b1 & 0x7F
            if n == 126:
                n = struct.unpack(">H", self.need(2))[0]
            elif n == 127:
                n = struct.unpack(">Q", self.need(8))[0]
            data = self.need(n)
        except (EOFError, ConnectionError):
            return ("eof", "")
        except TimeoutError:
            return ("timeout", "")
        op = b0 & 0x0F
        if op == 8:
            code = struct.unpack(">H", data[:2])[0] if len(data) >= 2 else None
            return ("close", {"code": code, "reason": data[2:].decode()})
        return ({1: "text", 2: "binary", 9: "ping", 10: "pong"}.get(op, str(op)), data.decode(errors="replace"))

    def send(self, opcode, data=b""):
        mask = os.urandom(4)
        assert len(data) < 126
        self.sock.sendall(bytes([0x80 | opcode, 0x80 | len(data)]) + mask + bytes(c ^ mask[i % 4] for i, c in enumerate(data)))

    def close(self):
        try:
            self.send(8, struct.pack(">H", 1000))
        except OSError:
            pass
        self.sock.close()
