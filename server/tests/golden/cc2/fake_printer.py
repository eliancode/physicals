#!/usr/bin/env python3
"""A fake Elegoo Centauri Carbon 2 on 127.0.0.1: MQTT, HTTP upload/download, MJPEG camera and UDP discovery.

It answers like `crates/physical-device-cc2/src/testkit.rs` (MQTT) and the fakes in that crate's tests (HTTP,
camera). Python 3 standard library only. Every port is picked by the kernel.

    python3 -I fake_printer.py [--serial F012AB] [--code SECRET-7731] [--camera off] [--no-suback]
                               [--response-qos 1]

The first stdout line is {"mqtt":p,"http":p,"camera":p,"discovery":p}. Then every stdin line is one JSON command,
answered by exactly one stdout line:

    {"cmd":"set", ...}     any of: status (object), history (list), files ({name: size}), errors ({"1020": 1009}),
                           silent ([1022]), file_detail (object|null), register_error (string|null),
                           http_faults (list, see below)                                  -> {"ok":true}
    {"cmd":"requests"}     -> {"requests":[[method, params], ...], "registrations": n}
    {"cmd":"http_log"}     -> {"http":[{"conn":n,"method","path","headers":{..},"len","md5"}, ...]}
    {"cmd":"kill_mqtt"}    close every MQTT connection                                    -> {"ok":true}
    {"cmd":"quit"}         (also: stdin closed)

An HTTP fault {"at": i, ...} applies to the i-th request (0-based, counted from the last `set`):
    "raw": "HTTP/1.1 500 ...\\r\\n..."  send these bytes instead of the normal reply
    "close": true                      close the connection afterwards (with no "raw": close without answering)
    "after_head": true                 act after the request head, without reading the body
"""
import argparse
import hashlib
import json
import socket
import sys
import threading
import time
from urllib.parse import parse_qs, urlsplit

JPEG = bytes([0xFF, 0xD8, 0xFF, 0xDB, 0x00, 0x04, 1, 2, 0xFF, 0xD9])


def compact(value):
    return json.dumps(value, separators=(",", ":"), ensure_ascii=False).encode()


def idle_status():
    return {
        "machine_status": {"status": 1, "sub_status": 0, "exception_status": []},
        "print_status": {},
        "extruder": {"temperature": 25.0, "target": 0},
        "heater_bed": {"temperature": 24.0, "target": 0},
    }


class State:
    def __init__(self, args):
        self.lock = threading.RLock()
        self.sn = args.serial
        self.code = args.code
        self.suback = not args.no_suback
        self.response_qos = args.response_qos
        self.status = idle_status()
        self.requests = []
        self.errors = {}
        self.silent = set()
        self.files = {}
        self.file_detail = None
        self.history = []
        self.register_error = None
        self.registrations = 0
        self.client = None
        self.http_faults = []
        self.http_index = 0
        self.http_log = []
        self.mqtt_socks = set()
        self.camera = None

    # testkit.rs FakeCc2::on_publish
    def on_publish(self, topic, payload):
        try:
            v = json.loads(payload)
        except ValueError:
            return []
        if not isinstance(v, dict):
            return []
        base = "elegoo/" + self.sn
        with self.lock:
            if topic == base + "/api_register":
                client, req = v.get("client_id"), v.get("request_id")
                if not isinstance(client, str) or not isinstance(req, str):
                    return []
                error = self.register_error or "ok"
                if error == "ok":
                    self.client = client
                    self.registrations += 1
                return [(f"{base}/{req}/register_response", compact({"client_id": client, "error": error}))]
            if self.client is None or topic != f"{base}/{self.client}/api_request":
                return []
            ident, method = v.get("id"), v.get("method")
            if not isinstance(ident, int) or not isinstance(method, int) or method < 0:
                return []
            params = v.get("params")
            self.requests.append([method, params])
            if method == 1042:
                self.camera_on()
            if method in self.silent:
                return []
            code = self.errors.get(method, 0)
            if method == 1002:
                result = dict(self.status) if isinstance(self.status, dict) else self.status
            elif method == 1036:
                result = {"history_task_list": self.history}
            elif method == 1046:
                name = params.get("filename") if isinstance(params, dict) else None
                result = {"size": self.files[name]} if name in self.files else {}
            else:
                result = {}
            if method == 1046 and "size" not in result and code == 0:
                code = 1021
            if method == 1046 and self.file_detail is not None:
                result = dict(self.file_detail)
            result["error_code"] = code
            return [(f"{base}/{self.client}/api_response",
                     compact({"id": ident, "method": method, "result": result}))]

    def camera_on(self):
        with self.lock:
            if self.camera is not None and not self.camera[1]:
                self.camera[0].listen()
                self.camera[1] = True
                threading.Thread(target=accept, args=(self.camera[0], serve_camera, self), daemon=True).start()


def accept(listener, handler, state):
    number = 0
    while True:
        try:
            sock, _ = listener.accept()
        except OSError:
            return
        threading.Thread(target=handler, args=(sock, state, number), daemon=True).start()
        number += 1


# ---- MQTT 3.1.1 -----------------------------------------------------------------------------------------------

def packet(first, body):
    out, n = bytearray([first]), len(body)
    while True:
        byte, n = n % 128, n // 128
        out.append(byte | (0x80 if n else 0))
        if not n:
            return bytes(out) + body


def take_packet(buf):
    """(first byte, body, bytes used), or None until a whole packet is there."""
    length, shift, i = 0, 0, 1
    while True:
        if i >= len(buf):
            return None
        byte = buf[i]
        length |= (byte & 0x7F) << shift
        shift += 7
        i += 1
        if not byte & 0x80:
            break
        if i > 4:
            raise ValueError("bad remaining length")
    if len(buf) < i + length:
        return None
    return buf[0], bytes(buf[i:i + length]), i + length


def string(body, at):
    n = int.from_bytes(body[at:at + 2], "big")
    return body[at + 2:at + 2 + n].decode("utf-8", "replace"), at + 2 + n


def check_login(body, code):
    _, at = string(body, 0)          # "MQTT"
    flags = body[at + 1]
    at += 4                          # level, flags, keep alive
    _, at = string(body, at)         # client id
    if flags & 0x04:                 # will
        _, at = string(body, at)
        _, at = string(body, at)
    user = password = None
    if flags & 0x80:
        user, at = string(body, at)
    if flags & 0x40:
        password, at = string(body, at)
    return user == "elegoo" and password == code


def serve_mqtt(sock, state, _number):
    with state.lock:
        state.mqtt_socks.add(sock)
    buf, subs, next_id = bytearray(), set(), 0
    try:
        while True:
            data = sock.recv(65536)
            if not data:
                return
            buf += data
            out = bytearray()
            while (got := take_packet(buf)) is not None:
                first, body, used = got
                del buf[:used]
                kind = first >> 4
                if kind == 1:        # CONNECT
                    out += packet(0x20, bytes([0, 0 if check_login(body, state.code) else 4]))
                elif kind == 8:      # SUBSCRIBE
                    ident, at, codes = body[:2], 2, bytearray()
                    while at < len(body):
                        path, at = string(body, at)
                        subs.add(path)
                        at += 1
                        codes.append(1)
                    if state.suback:
                        out += packet(0x90, ident + bytes(codes))
                elif kind == 3:      # PUBLISH
                    qos = (first >> 1) & 3
                    topic, at = string(body, 0)
                    if qos:
                        ident = body[at:at + 2]
                        at += 2
                        out += packet(0x40, ident)
                    for reply_topic, payload in state.on_publish(topic, body[at:]):
                        if reply_topic not in subs:
                            continue
                        head = len(reply_topic.encode()).to_bytes(2, "big") + reply_topic.encode()
                        if state.response_qos:
                            next_id = next_id % 65535 + 1
                            out += packet(0x32, head + next_id.to_bytes(2, "big") + payload)
                        else:
                            out += packet(0x30, head + payload)
                elif kind == 12:     # PINGREQ
                    out += bytes([0xD0, 0x00])
                elif kind == 14:     # DISCONNECT
                    return
            if out:
                sock.sendall(out)
    except (OSError, ValueError):
        return
    finally:
        with state.lock:
            state.mqtt_socks.discard(sock)
        sock.close()


# ---- HTTP: PUT /upload and GET /download ------------------------------------------------------------------------

def reply(status, body):
    return (f"HTTP/1.1 {status}\r\ncontent-type: text/plain; charset=utf-8\r\n"
            f"content-length: {len(body)}\r\n\r\n").encode() + body


def serve_http(sock, state, number):
    buf = bytearray()
    try:
        while True:
            while b"\r\n\r\n" not in buf:
                data = sock.recv(65536)
                if not data:
                    return
                buf += data
            end = buf.index(b"\r\n\r\n") + 4
            lines = buf[:end].decode("latin-1").split("\r\n")
            del buf[:end]
            method, path, _ = lines[0].split(" ", 2)
            headers = {}
            for line in lines[1:]:
                if ":" in line:
                    k, v = line.split(":", 1)
                    headers[k.strip().lower()] = v.strip()
            length = int(headers.get("content-length", "0"))
            with state.lock:
                index = state.http_index
                state.http_index += 1
                fault = next((f for f in state.http_faults if f.get("at") == index), None)
            if not (fault and fault.get("after_head")):
                while len(buf) < length:
                    data = sock.recv(65536)
                    if not data:
                        return
                    buf += data
                body = bytes(buf[:length])
                del buf[:length]
                with state.lock:
                    state.http_log.append({"conn": number, "method": method, "path": path, "headers": headers,
                                           "len": len(body), "md5": hashlib.md5(body).hexdigest()})
            if fault:
                if "raw" in fault:
                    sock.sendall(fault["raw"].encode("latin-1"))
                if fault.get("close") or fault.get("after_head"):
                    if fault.get("after_head"):
                        # Close only once the client has stopped sending, so it reads the reply, not a reset.
                        sock.shutdown(socket.SHUT_WR)
                        sock.settimeout(1)
                        try:
                            while sock.recv(65536):
                                pass
                        except OSError:
                            pass
                    return
                continue
            url = urlsplit(path)
            if method == "PUT" and url.path == "/upload":
                sock.sendall(reply("200 OK", b'{"error_code":0}'))
            elif method == "GET" and url.path == "/download":
                query = {k: v[0] for k, v in parse_qs(url.query, keep_blank_values=True).items()}
                name, token = query.get("file_name", ""), query.get("X-Token", "")
                if name == "/gone.mp4":
                    sock.sendall(reply("404 Not Found", b""))
                elif name == "/refused.mp4":
                    sock.sendall(reply("200 OK", b'{"error_code":1020}'))
                elif name == "/page.mp4":
                    sock.sendall(reply("200 OK", b"  <html>no</html>"))
                elif name == "/empty.mp4":
                    sock.sendall(reply("200 OK", b""))
                else:
                    sock.sendall(reply("200 OK", f"video {name} {token}".encode()))
            else:
                sock.sendall(reply("404 Not Found", b""))
    except (OSError, ValueError):
        return
    finally:
        sock.close()


# ---- camera and discovery ---------------------------------------------------------------------------------------

def camera_stream():
    return (b"HTTP/1.1 200 OK\r\nContent-Type: multipart/x-mixed-replace; boundary=frame\r\n\r\n"
            b"--frame\r\nContent-Type: image/jpeg\r\nContent-Length: %d\r\n\r\n" % len(JPEG)
            + JPEG + b"\r\n--frame\r\nContent-Type: image/jpeg\r\n\r\n\xff\xd8\xff")


def serve_camera(sock, _state, _number):
    try:
        sock.recv(512)
        sock.sendall(camera_stream())
        # The stream never ends by itself: wait for the client to hang up.
        sock.settimeout(30)
        while sock.recv(512):
            pass
    except OSError:
        pass
    finally:
        sock.close()


def serve_discovery(sock, state):
    while True:
        try:
            data, peer = sock.recvfrom(512)
            v = json.loads(data)
        except ValueError:
            continue
        except OSError:
            return
        if isinstance(v, dict) and v.get("method") == 7000 and v.get("id") == 0:
            sock.sendto(compact({"id": 0, "result": {
                "sn": state.sn, "ip": "127.0.0.1", "host_name": "CC2-fake", "machine_model": "Centauri Carbon 2",
                "protocol_version": "1.0.0", "token_status": 1, "lan_status": 1}}), peer)


def listener(listen=True):
    s = socket.socket()
    s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    s.bind(("127.0.0.1", 0))
    if listen:
        s.listen()
    return s


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--serial", default="F012AB")
    ap.add_argument("--code", default="SECRET-7731")
    ap.add_argument("--camera", choices=["on", "off"], default="on")
    ap.add_argument("--no-suback", action="store_true")
    ap.add_argument("--response-qos", type=int, choices=[0, 1], default=0)
    args = ap.parse_args()
    state = State(args)

    mqtt, http = listener(), listener()
    # A bound but not listening socket refuses connections: the camera while its stream is off.
    camera = listener(listen=False)
    udp = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    udp.bind(("127.0.0.1", 0))
    state.camera = [camera, False]
    if args.camera == "on":
        state.camera_on()
    threading.Thread(target=accept, args=(mqtt, serve_mqtt, state), daemon=True).start()
    threading.Thread(target=accept, args=(http, serve_http, state), daemon=True).start()
    threading.Thread(target=serve_discovery, args=(udp, state), daemon=True).start()

    def say(value):
        sys.stdout.write(json.dumps(value) + "\n")
        sys.stdout.flush()

    say({"mqtt": mqtt.getsockname()[1], "http": http.getsockname()[1], "camera": camera.getsockname()[1],
         "discovery": udp.getsockname()[1]})
    sys.stdin.reconfigure(encoding="utf-8")
    for line in sys.stdin:
        if not line.strip():
            continue
        command = json.loads(line)
        name = command.get("cmd")
        if name == "set":
            with state.lock:
                for key in ("status", "history", "file_detail", "register_error"):
                    if key in command:
                        setattr(state, key, command[key])
                if "files" in command:
                    state.files.update(command["files"])
                if "errors" in command:
                    state.errors = {int(k): v for k, v in command["errors"].items()}
                if "silent" in command:
                    state.silent = set(command["silent"])
                if "http_faults" in command:
                    state.http_faults, state.http_index = command["http_faults"], 0
            say({"ok": True})
        elif name == "requests":
            with state.lock:
                say({"requests": state.requests, "registrations": state.registrations})
        elif name == "http_log":
            with state.lock:
                say({"http": state.http_log})
        elif name == "kill_mqtt":
            with state.lock:
                for sock in list(state.mqtt_socks):
                    try:
                        sock.shutdown(socket.SHUT_RDWR)
                    except OSError:
                        pass
            say({"ok": True})
        elif name == "quit":
            say({"ok": True})
            break
        else:
            say({"error": f"unknown command {name!r}"})
    time.sleep(0.05)


if __name__ == "__main__":
    main()
