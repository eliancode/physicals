"""Exercise the embedded app in a mock MCP host; never use a real queue or printer.

Run with `uv run --with playwright python apps/test_viewer.py` and Chromium.
"""

import base64
import json
import re
import shutil
import unittest
from datetime import datetime
from pathlib import Path

from playwright.sync_api import expect, sync_playwright

APP = Path(__file__).parent
WORKBENCH = (
    (APP / "viewer.html")
    .read_text()
    .replace("__GEIST_WOFF2__", base64.b64encode((APP / "fonts/geist-latin.woff2").read_bytes()).decode())
    .replace("__VIEWER_QUEUE_URL__", "https://mock.invalid/queue")
)
HTML = WORKBENCH.replace("__VIEWER_QUEUE_TOKEN__", "fixture")
# The policy T3 Code puts at the top of a card.
CSP = (
    "default-src 'none'; script-src 'unsafe-inline' https://cdn.jsdelivr.net; style-src 'unsafe-inline' "
    "https://cdn.jsdelivr.net; img-src data: blob:; font-src data:; connect-src https://mock.invalid; "
    "frame-src blob:; object-src 'none'; base-uri 'none'; form-action 'none'"
)


def card(html, version="saved"):
    """A saved card: apps/card.html around a workbench, the way the server builds it."""
    page = (
        (APP / "card.html")
        .read_text()
        .replace("__CARD_SERVER__", "https://mock.invalid")
        .replace("__CARD_TOKEN__", "fixture")
        .replace("__CARD_VERSION__", version)
        .replace("__CARD_APP__", json.dumps(html).replace("<", "\\u003c"))
    )
    doctype = "<!doctype html>"
    assert page.startswith(doctype)
    return f'{doctype}<meta http-equiv="Content-Security-Policy" content="{CSP}">{page[len(doctype):]}'


HOST = """
<style>body{margin:0}iframe{border:0;width:100%;height:100%}</style>
<iframe sandbox="allow-scripts"></iframe>
<script>
const frame = document.querySelector('iframe');
const send = msg => frame.contentWindow.postMessage({jsonrpc:'2.0', ...msg}, '*');
const notify = (name, params) => send({method:'ui/notifications/' + name, params});
let pages = [], simPages = {}, initialized = false, loads = 0, opened = 0, messages = [], refusal = null;
frame.addEventListener('load', () => loads++);
window.addEventListener('message', ({data:msg}) => {
  const {id, method, params} = msg;
  if (method === 'ui/initialize') {
    opened++;
    send({id, result:{hostContext:{theme:'light'}}});
  }
  if (method === 'ui/notifications/initialized') initialized = true;
  if (method === 'ui/request-display-mode') send({id, result:params});
  if (method === 'ui/message') {
    messages.push(params);
    send(refusal ? {id, error:{code:-32000, message:refusal}} : {id, result:{}});
  }
  if (method === 'tools/call') {
    const {sha256, page} = params.arguments;
    send({id, result: sha256 ? (simPages[sha256] || [])[page] : pages[page]});
  }
});
</script>
"""


def sim_pages(sim, per_page=2, split=None):
    """The pages `physical-sim-result` cuts a result into: a header, then chunks, `per_page` chunks to a page.

    `sim` has times, time_unit, objects (name, role, positions, triangles, strips, values, displacement), fields,
    bodies (name, shape, poses), particles (name, radius, positions) and series, notes. `split` cuts each array into
    chunks of that many numbers, so one array arrives over several chunks, each with its start offset.
    """
    chunks = []

    def push(head, data):
        start = 0
        while True:
            take = len(data) - start if split is None else min(len(data) - start, split)
            chunks.append({**head, "start": start, "data": data[start : start + take]})
            start += take
            if start >= len(data):
                break

    objects = sim.get("objects", [])
    for i, o in enumerate(objects):
        push({"what": "positions", "object": i}, o["positions"])
        if o.get("triangles"):
            push({"what": "triangles", "object": i}, o["triangles"])
        if o.get("strips"):
            push({"what": "strips", "object": i}, o["strips"])
    for i, o in enumerate(objects):
        for s, d in enumerate(o.get("displacement", [])):
            push({"what": "displacement", "object": i, "step": s}, d)
    for f in sim.get("fields", []):
        for i, o in enumerate(objects):
            for s, values in enumerate(o.get("values", {}).get(f["name"], [])):
                push({"what": "values", "object": i, "field": f["name"], "step": s}, values)
    for i, b in enumerate(sim.get("bodies", [])):
        push({"what": "poses", "body": i}, b["poses"])
    for i, p in enumerate(sim.get("particles", [])):
        for s, positions in enumerate(p["positions"]):
            push({"what": "particles", "set": i, "step": s}, positions)
    groups = [chunks[k : k + per_page] for k in range(0, len(chunks), per_page)]
    header = {
        "kind": "simulation",
        "format": "physical-sim-result",
        "version": 1,
        "page_count": len(groups) + 1,
        "times": sim["times"],
        "time_unit": sim.get("time_unit", "s"),
        "bbox": sim_bbox(sim),
        "objects": [
            {
                "name": o["name"],
                "role": o["role"],
                "vertex_count": len(o["positions"]) // 3,
                "triangle_count": len(o.get("triangles", [])) // 3,
                "strip_count": max(len(o.get("strips", [])) - 1, 0),
                "fields": list(o.get("values", {}).keys()),
                "has_displacement": bool(o.get("displacement")),
            }
            for o in objects
        ],
        "fields": sim_fields(sim),
        "bodies": [{"name": b["name"], "shape": b["shape"]} for b in sim.get("bodies", [])],
        "particles": [
            {"name": p["name"], "radius": p["radius"], "count": len(p["positions"][0]) // 3}
            for p in sim.get("particles", [])
        ],
        "series": sim.get("series", []),
        "notes": sim.get("notes", []),
        "next_page": 1 if groups else None,
    }
    pages = [header]
    for k, group in enumerate(groups):
        pages.append({"kind": "simulation", "chunks": group, "next_page": k + 2 if k + 1 < len(groups) else None})
    return pages


def sim_bbox(sim):
    points = []
    for o in sim.get("objects", []):
        if o["role"] != "body":
            points += [o["positions"][k : k + 3] for k in range(0, len(o["positions"]), 3)]
    for p in sim.get("particles", []):
        points += [step[k : k + 3] for step in p["positions"] for k in range(0, len(step), 3)]
    for b in sim.get("bodies", []):
        points += [b["poses"][k : k + 3] for k in range(0, len(b["poses"]), 7)]
    if not points:  # the card always has a frame, as the server's result does
        return {"min": [0, 0, 0], "max": [1, 1, 1]}
    return {
        "min": [min(p[i] for p in points) for i in range(3)],
        "max": [max(p[i] for p in points) for i in range(3)],
    }


def sim_fields(sim):
    n = len(sim["times"])
    out = []
    for f in sim.get("fields", []):
        steps = [[] for _ in range(n)]
        for o in sim.get("objects", []):
            for s, values in enumerate(o.get("values", {}).get(f["name"], [])):
                steps[s] += values
        every = [v for step in steps for v in step]
        out.append(
            {
                "name": f["name"],
                "label": f["label"],
                "unit": f["unit"],
                "range": [min(every), max(every)] if every else [0, 0],
                "step_ranges": [[min(v), max(v)] if v else [0, 0] for v in steps],
            }
        )
    return out


SHA_A, SHA_B = "a" * 64, "b" * 64
STRESS = {"name": "S_vm", "label": "Stress (von Mises)", "unit": "MPa"}
TEMPERATURE = {"name": "T", "label": "Temperature", "unit": "K"}


def stress_part(size=10.0, scale=1.0, temperature=False):
    """Two triangles on a square, with stress over two steps; the second step peaks at 120 MPa times `scale`."""
    values = {"S_vm": [[v * scale for v in step] for step in [[0, 10, 20, 30], [40, 50, 60, 120]]]}
    if temperature:
        values["T"] = [[300, 310, 320, 330], [300, 350, 400, 450]]
    return {
        "name": "part",
        "role": "part",
        "positions": [0, 0, 0, size, 0, 0, 0, size, 0, size, size, 0],
        "triangles": [0, 1, 2, 1, 3, 2],
        "values": values,
    }


def variant(sha, label=""):
    return {"label": label, "args": {"kind": "simulation", "sha256": sha}}


def sim_content(view, variants, display=None, summary=None):
    return {
        "viewer": {"kind": "simulation", "data_tool": "preview_data", "variants": variants},
        "view": view,
        "title": "Bracket under 50 N",
        "summary": summary
        or {
            "question": "Does the bracket hold 50 N?",
            "decision": "Print it in PETG",
            "assumptions": "Static load, PETG at 60 MPa",
            "verdict": "ok",
            "reason": "Peak stress is below the allowable.",
        },
        "display": {
            "field": None,
            "scale": {"mode": "auto", "min": None, "max": None, "limit": None},
            "deform": None,
            "step": "last",
            "animate": False,
            "camera": "iso",
            "labels": [],
            **(display or {}),
        },
    }


def brick(name, size, **more):
    """A box around the origin the way cad_build draws a part: per face its own corners, two triangles and a name."""
    half = [c / 2 for c in size]
    positions, triangles, names, middles = [], [], [], []
    for axis in range(3):
        for sign in (1, -1):
            u, v = (axis + 1) % 3, (axis + 2) % 3
            first = len(positions) // 3
            for a, b in ((-1, -1), (1, -1), (1, 1), (-1, 1)):
                corner = [0, 0, 0]
                corner[axis], corner[u], corner[v] = sign * half[axis], a * half[u], b * half[v]
                positions += corner
            order = (0, 1, 2, 0, 2, 3) if sign > 0 else (0, 2, 1, 0, 3, 2)
            triangles += [first + i for i in order]
            names.append(f"flat {'xyz'[axis]}={sign * half[axis]:g} facing {'+' if sign > 0 else '-'}{'XYZ'[axis]}")
            middles += [sign * half[axis] if i == axis else 0 for i in range(3)]
    return {
        "name": name,
        "count": 1,
        "colour": None,
        "size": list(size),
        "bought": False,
        "positions": positions,
        "triangles": triangles,
        "faces": [2 * i for i in range(6)],
        "face_names": names,
        # Not the box's outline: the middle of each face, so that a click there has something to snap to.
        "edges": middles,
        **more,
    }


def design_content(kinds, instances, **more):
    """What `cad_build` keeps for the card. The person's test design is a base with a peg upside down on it."""
    return {
        "format": "physical-design",
        "version": 1,
        "name": "peg_board",
        "size": [40, 20, 20],
        "kinds": kinds,
        "instances": instances,
        "sizes": [{"name": "PEG", "value": 10, "note": "side of the peg"}, {"name": "WALL", "value": 2.4}],
        "warnings": [],
        "moves": [],
        "steps": [],
        "buy": [],
        "tools": [],
        **more,
    }


AT_ORIGIN = [0, 0, 0, 1, 0, 0, 0]
PEG_BOARD = design_content(
    [brick("base", (40, 20, 10), colour="#5b8def"), brick("peg", (10, 10, 10))],
    [{"kind": 0, "place": AT_ORIGIN}, {"kind": 1, "place": [0, 0, 10, 0, 1, 0, 0]}],
    moves=[
        {"name": "Lift the peg", "parts": [{"instances": [1], "during": [0, 1], "slide": [0, 0, 30]}]},
        {"name": "Turn the peg", "parts": [{"instances": [1], "during": [0, 1], "turn": 90, "at": [0, 0, 0], "axis": [0, 0, 1]}]},
    ],
    steps=[
        {"text": "Put the base down.", "instances": [0]},
        {"text": "Press the peg in.", "instances": [1], "from": [0, 0, 30]},
    ],
    buy=[{"name": "Glue", "count": 2, "note": "any"}],
    tools=["2 mm hex key"],
)


class Viewer(unittest.TestCase):
    """The workbench on its own, directly in the host's frame."""

    PAGE = HTML
    DEPTH = 1

    @classmethod
    def setUpClass(cls):
        cls.runtime = sync_playwright().start()
        cls.browser = cls.runtime.chromium.launch(
            executable_path=shutil.which("chromium"), args=["--enable-unsafe-swiftshader"]
        )

    @classmethod
    def tearDownClass(cls):
        cls.browser.close()
        cls.runtime.stop()

    def setUp(self):
        self.posts = []
        self.current = None
        self.errors = []
        self.snapshot = {
            "printers": [{"device_id": "a", "name": "Studio", "state": "idle"}],
            "queue": [
                {"request_id": "1", "device_id": "a", "title": "Knob", "material": "PLA"},
                {"request_id": "2", "device_id": "a", "title": "Base", "material": "PETG"},
            ],
        }
        self.page = self.browser.new_page(viewport={"width": 760, "height": 900})
        self.addCleanup(self.page.close)
        self.page.on("pageerror", lambda exc: self.errors.append(str(exc)))
        self.page.route("https://mock.invalid/**", self.serve_queue)
        self.page.route("https://host.invalid/", lambda r: r.fulfill(content_type="text/html", body=HOST))
        self.page.goto("https://host.invalid/")
        self.open(self.PAGE)

    def open(self, html):
        self.page.evaluate("html => { initialized = false; loads = opened = 0; frame.srcdoc = html; }", html)
        self.page.wait_for_function("initialized")
        self.app = self.page.frames[self.DEPTH]

    def tearDown(self):
        self.assertEqual(self.errors, [])

    def serve_queue(self, route):
        if "/viewer/app" in route.request.url:
            self.serve_app(route)
            return
        if self.snapshot is None:
            route.abort()
            return
        if route.request.method == "POST":
            self.posts.append((route.request.url, json.loads(route.request.post_data)))
        route.fulfill(json=self.snapshot, headers={"Access-Control-Allow-Origin": "*"})

    def serve_app(self, route):
        """The server's current workbench: `self.current` is its (version, html), None when it is out of reach."""
        cors = {"Access-Control-Allow-Origin": "*"}
        if self.current is None:
            route.abort()
        elif route.request.url.endswith("?have=" + self.current[0]):
            route.fulfill(status=204, headers=cors)
        else:
            version, html = self.current
            route.fulfill(json={"app": "physical-viewer", "version": version, "html": html}, headers=cors)

    def result(self, kind, pages=(), **content):
        self.page.evaluate(
            """([structuredContent, data]) => {
              pages = data.map(structuredContent => ({structuredContent}));
              notify('tool-result', { structuredContent });
            }""",
            [{"viewer": {"kind": kind, "data_tool": "preview_data"}, **content}, pages],
        )

    def test_review(self):
        layers = [
            {"index": i, "z": (i + 1) / 5, "paths": [{"t": "wall", "pts": [0, 0, 1, 0, 1, 1]}]}
            for i in range(3)
        ]
        self.result(
            "gcode",
            [
                {"layer_count": 3, "layers": layers[:1], "next_page": 1},
                {"layer_count": 3, "layers": layers[1:]},
            ],
            title="Example",
            request_id="req_1",
            checks=[{"name": "fits_bed", "ok": False, "detail": "Outside print area"}],
        )
        expect(self.app.get_by_text("Failed: Fits bed", exact=False)).to_be_visible()
        expect(self.app.locator("#layerLabel")).to_have_text("Layer 3 / 3", timeout=15000)
        self.app.get_by_role("slider").press("Home")
        expect(self.app.locator("#zLabel")).to_have_text("Z 0.20 mm")
        self.app.get_by_role("button", name="Next layer").click()
        expect(self.app.locator("#layerLabel")).to_have_text("Layer 2 / 3")
        self.app.get_by_role("button", name="Single layer").click()
        self.app.get_by_role("button", name="Travel").click()
        self.app.get_by_role("button", name="Fullscreen").click()
        expect(self.app.get_by_role("button", name="Exit fullscreen")).to_be_visible()
        self.result("model", [{"positions": [0, 0, 0, 3, 0, 0, 0, 3, 0]}], name="test")
        expect(self.app.locator("#controls")).to_be_hidden()
        expect(self.app.locator("#warnings")).to_be_hidden()
        self.app.get_by_role("button", name="Wireframe").click()
        self.app.get_by_role("button", name="Top").click()
        self.app.get_by_role("button", name="Fit to view").click()
        expect(self.app.get_by_role("button", name="Isometric view")).to_have_attribute(
            "aria-pressed", "true"
        )
        self.assertEqual(self.posts, [])

    def print_now(self, **more):
        return {
            "device_id": "a", "printer": "Printer", "state": "printing", "file": "knob.gcode", "title": "Knob",
            "request_id": "1", "request_state": "running", "percent": 40, "layer": 2, "total_layers": 5,
            "remaining_s": 720, "at": "2026-12-24T21:00:00+01:00",
            "viewer": {"kind": "print", "data_tool": "preview_data"}, **more,
        }  # fmt: skip

    def poll(self, **more):
        self.snapshot = self.print_now(**more)
        self.app.evaluate("document.dispatchEvent(new Event('visibilitychange'))")

    def test_a_running_print_is_live_and_ends_as_its_request_did(self):
        layers = [
            {"index": i, "z": (i + 1) / 5, "paths": [{"t": "wall", "pts": [0, 0, 1, 0, 1, 1]}]} for i in range(5)
        ]
        self.snapshot = self.print_now()
        self.result("print", [{"layer_count": 5, "layers": layers}], **self.print_now())
        card = self.app.locator("#cards")
        expect(card).to_contain_text("40%")
        expect(card).to_contain_text("12 min left")
        expect(card).to_contain_text("Layer 2 / 5")
        expect(card).not_to_contain_text("As of")
        expect(self.app.locator("#view canvas")).to_be_visible(timeout=15000)
        expect(self.app.locator("#progress")).to_be_hidden(timeout=15000)
        expect(self.app.locator("#controls")).to_be_hidden()

        self.poll(percent=97, layer=5, remaining_s=0)
        expect(card).to_contain_text("Almost done")
        self.poll(state="offline", file=None, percent=None)
        expect(self.app.locator("#status")).to_have_text("Offline")
        expect(card).to_contain_text("97%")
        # The printer is idle a moment before the server has settled the request.
        idle = {"state": "idle", "file": None, "percent": None, "layer": None}
        self.poll(**idle)
        expect(card).to_contain_text("97%")
        self.poll(**idle, request_state="done")
        expect(self.app.locator("#status")).to_have_text("Finished")
        expect(card).to_contain_text("100%")
        self.assertEqual(self.posts, [])

    def test_a_print_the_server_did_not_start_shows_numbers_and_just_ends(self):
        self.snapshot = None
        sc = self.print_now(request_id=None, request_state=None, viewer={"kind": "print"})
        self.page.evaluate(
            "structuredContent => notify('tool-result', {structuredContent})", sc
        )
        card = self.app.locator("#cards")
        expect(card).to_contain_text("As of")
        expect(card).to_contain_text("No layers to show")
        expect(self.app.locator("#viewWrap")).to_be_hidden()
        self.poll(state="idle", file=None, viewer={"kind": "print"})
        expect(self.app.locator("#status")).to_have_text("Ended")
        expect(card).to_contain_text("40%")

    def test_live_host_appearance_preserves_the_open_schedule(self):
        self.result("queue")
        expect(self.app.locator("#status")).to_have_text("Live")
        self.app.locator(".job .action").first.click()
        self.app.get_by_role("button", name="Later").click()
        time = self.app.get_by_label("Do not print before")
        time.fill("21:05")
        self.page.evaluate(
            """notify('host-context-changed', {theme: 'dark', styles: {variables: {
              '--font-sans': 'monospace', '--color-text-primary': '#e0e0ff'
            }}})"""
        )
        expect(self.app.get_by_role("heading", name="Print queue")).to_have_css("font-family", "monospace")
        expect(self.app.locator("body")).to_have_css("color", "rgb(224, 224, 255)")
        expect(time).to_have_value("21:05")
        self.assertEqual(self.posts, [])

    def test_a_confirmation_says_when_the_camera_records(self):
        self.snapshot["queue"][1]["time_lapse"] = True
        self.result("queue")
        self.app.locator(".job .action").first.click()
        expect(self.app.locator(".confirm")).not_to_contain_text("time-lapse")
        self.app.locator(".job .action").last.click()
        expect(self.app.locator(".confirm")).to_contain_text("camera records a time-lapse")

    def test_scheduling_is_local_to_one_job_and_requires_confirmation(self):
        self.result("queue")
        expect(self.app.locator("#status")).to_have_text("Live")
        self.app.locator(".job .action").first.click()
        self.app.get_by_role("button", name="Later").click()
        expect(self.app.locator(".confirm .primary")).to_be_disabled()
        self.app.get_by_label("Do not print before").fill("11:55")
        self.app.get_by_label("Do not print before").press("Escape")
        self.app.locator(".job .action").last.click()
        expect(self.app.locator(".confirm")).to_contain_text("PETG")
        expect(self.app.locator(".confirm .primary")).to_have_text("Bed clear, print now")
        self.app.get_by_role("button", name="Later").click()
        self.app.get_by_label("Do not print before").fill("21:05")
        self.assertEqual(self.posts, [])
        self.app.locator(".confirm .primary").click()
        expect(self.app.locator("#status")).to_have_text("Start scheduled")
        self.assertEqual(len(self.posts), 1)
        url, payload = self.posts[0]
        self.assertTrue(url.endswith("/start"))
        self.assertEqual(payload["request_id"], "2")
        self.assertTrue(payload["bed_clear"] and payload["filament_loaded"])
        self.assertEqual(
            datetime.fromisoformat(payload["not_before"]).astimezone().strftime("%H:%M"), "21:05"
        )

    def test_polling_cannot_change_a_confirmation_into_a_different_print(self):
        self.result("queue")
        expect(self.app.locator("#status")).to_have_text("Live")
        self.app.locator(".job .action").first.click()
        self.snapshot["queue"].reverse()
        self.app.evaluate("document.dispatchEvent(new Event('visibilitychange'))")
        expect(self.app.locator(".confirm")).to_have_count(0)
        self.assertEqual(self.posts, [])
        self.app.locator(".job .action").first.click()
        self.app.get_by_text("Bed clear, print now").click()
        expect(self.app.locator("#status")).to_have_text("Print sent")
        self.assertEqual(
            self.posts,
            [
                (
                    "https://mock.invalid/queue/start",
                    {
                        "request_id": "2",
                        "token": "fixture",
                        "bed_clear": True,
                        "filament_loaded": True,
                    },
                )
            ],
        )

    def test_offline_card_and_busy_printer_never_offer_to_start(self):
        data, self.snapshot = self.snapshot, None
        self.result("queue", **data)
        expect(self.app.locator("#status")).to_have_text("Read only")
        expect(self.app.locator(".job button:enabled")).to_have_count(0)
        self.snapshot = data
        self.snapshot["printers"][0]["state"] = "printing"
        self.app.get_by_role("button", name="Retry").click()
        expect(self.app.locator("#status")).to_have_text("Live")
        expect(self.app.locator(".action")).to_have_count(0)
        self.assertEqual(self.posts, [])

    def test_reorder_and_unschedule_are_not_starts(self):
        self.snapshot["printers"].append({"device_id": "b", "name": "Workshop", "state": "idle"})
        self.snapshot["queue"].append(
            {
                "device_id": "b",
                "title": "Foot",
                "request_id": "3",
                "scheduled_for": "2026-12-12T10:00:00Z",
            }
        )
        self.result("queue")
        self.app.get_by_role("button", name="Move up: Base").press("Enter")
        expect(self.app.locator("#status")).to_have_text("Order saved")
        self.assertEqual(self.posts[0][1]["order"], ["2", "1", "3"])
        self.app.get_by_role("button", name="Unschedule Foot").click()
        expect(self.app.locator("#status")).to_have_text("Schedule removed")
        self.assertEqual([url.split("/")[-1] for url, _ in self.posts], ["reorder", "unschedule"])
        self.assertEqual(self.posts[1][1]["device_id"], "b")

    def test_a_start_that_did_not_happen_says_why_and_offers_another_try(self):
        for job in self.snapshot["queue"]:
            job.pop("scheduled_for", None)
        self.snapshot["printing"] = []
        for printer in self.snapshot["printers"]:
            printer["state"] = "idle"
        self.snapshot["queue"][0].update(state="queued", reason="connection reset")
        self.result("queue")
        row = self.app.locator(".job").filter(has_text="Knob")
        expect(row).to_contain_text("Not started: connection reset")
        row.get_by_role("button", name="Try again").click()
        expect(self.app.locator(".confirm")).to_contain_text("Confirm the bed is clear")
        self.assertEqual(self.posts, [])

    def test_removing_a_queued_job_takes_a_second_press(self):
        self.snapshot["printers"][0]["state"] = "printing"
        self.result("queue")
        remove = self.app.get_by_role("button", name="Remove from queue: Base")
        remove.click()
        expect(self.app.locator(".confirm")).to_contain_text("Remove Base from the queue?")
        self.app.get_by_role("button", name="Keep").click()
        expect(remove).to_be_focused()
        remove.click()
        self.assertEqual(self.posts, [])
        self.snapshot["queue"].pop()
        self.app.get_by_role("button", name="Remove", exact=True).click()
        expect(self.app.locator("#status")).to_have_text("Removed from queue")
        self.assertEqual(
            self.posts, [("https://mock.invalid/queue/remove", {"request_id": "2", "token": "fixture"})]
        )
        expect(self.app.locator(".job")).to_have_count(1)
        # The last job can go too, with nothing left to reorder.
        expect(self.app.get_by_role("button", name="Remove from queue: Knob")).to_be_enabled()
        expect(self.app.get_by_role("button", name="Move up: Knob")).to_have_count(0)

    def test_a_queued_print_is_removed_on_its_own_card(self):
        job = self.snapshot["queue"][0]
        self.snapshot["request"] = {**job, "state": "queued"}
        self.result("model", [{"positions": [0, 0, 0, 3, 0, 0, 0, 3, 0]}], name="Knob", request_id="1")
        expect(self.app.locator("#status")).to_have_text("Queued")
        expect(self.app.get_by_role("button", name="Print\u2026 Knob")).to_be_visible()
        self.app.get_by_role("button", name="Remove from queue: Knob").click()
        self.snapshot["queue"].pop(0)
        self.snapshot["request"]["state"] = "cancelled"
        self.app.get_by_role("button", name="Remove", exact=True).click()
        expect(self.app.locator("#status")).to_have_text("Cancelled")
        self.assertEqual([url.split("/")[-1] for url, _ in self.posts], ["remove"])

    def theme(self, appearance, accent, **colors):
        """The host switches to a theme, the way T3 Code says it: its accent comes as the ring, "info" stays blue."""
        variables = {"--color-ring-primary": accent, "--color-background-info": "#3b82f6"}
        variables |= {"--color-" + name.replace("_", "-"): value for name, value in colors.items()}
        self.page.evaluate(
            """([theme, variables]) => {
              frame.style.colorScheme = theme;
              notify('host-context-changed', {theme, styles: {variables}});
            }""",
            [appearance, variables],
        )
        self.app.wait_for_function(
            "accent => getComputedStyle(document.documentElement).getPropertyValue('--accent-fill') === accent",
            arg=accent,
        )

    def test_any_host_theme_colours_the_card(self):
        self.result("queue")
        self.app.locator(".job .action").first.click()
        start = self.app.get_by_text("Bed clear, print now")
        for appearance, accent, rgb, text in [
            ("dark", "#e8d44d", "rgb(232, 212, 77)", "0 0 0"),
            ("light", "#0b5d4e", "rgb(11, 93, 78)", "1 1 1"),
            ("dark", "#b0b0b0", "rgb(176, 176, 176)", "0 0 0"),
        ]:
            self.theme(appearance, accent)
            expect(start).to_have_css("background-color", rgb)
            expect(start).to_have_css("color", f"color(srgb-linear {text})")
        # The thread's background, which may be a picture, shows through.
        expect(self.app.locator("body")).to_have_css("background-color", "rgba(0, 0, 0, 0)")

    def test_toolpaths_follow_the_theme_and_stay_distinct(self):
        layer = {"index": 0, "z": 1, "paths": [{"t": "wall", "pts": [0, 0, 9, 0, 9, 9, 0, 9, 0, 0]}]}
        self.result("gcode", [{"layer_count": 1, "layers": [layer]}])
        expect(self.app.locator("#layerLabel")).to_have_text("Layer 1 / 1", timeout=15000)
        swatches = """[...document.querySelectorAll('#legend button')].map(b => {
          b.setAttribute('aria-pressed', true);
          return getComputedStyle(b, ':before').backgroundColor;
        })"""
        for accent, rgb in [
            ("#8800ff", "rgb(136, 0, 255)"),
            ("#00b894", "rgb(0, 184, 148)"),
            ("#ff5a36", "rgb(255, 90, 54)"),
        ]:
            self.theme("dark", accent)
            colors = self.app.evaluate(swatches)
            self.assertEqual(colors[0], rgb)
            self.assertEqual(len(set(colors)), 5, colors)
        # A grey accent would look like "other".
        self.theme("dark", "#a3a3a3", text_secondary="#a3a3a3")
        self.assertEqual(len(set(self.app.evaluate(swatches))), 5)

    def test_the_open_model_is_recoloured(self):
        self.result("model", [{"positions": [0, 0, 0, 30, 0, 0, 0, 30, 0]}], name="Plate")
        expect(self.app.locator("#progress")).to_be_hidden(timeout=15000)
        self.app.get_by_role("button", name="Top").click()

        def middle():
            self.page.wait_for_timeout(400)
            shot = self.app.locator("#view").screenshot()
            return self.page.evaluate(
                """async png => {
                  const image = await createImageBitmap(await (await fetch('data:image/png;base64,' + png)).blob());
                  const c = new OffscreenCanvas(1, 1).getContext('2d');
                  c.drawImage(image, -Math.round(image.width / 2 - 20), -Math.round(image.height / 2 + 20));
                  return [...c.getImageData(0, 0, 1, 1).data];
                }""",
                base64.b64encode(shot).decode(),
            )

        self.theme("dark", "#ff2020")
        red = middle()
        self.assertGreater(red[0], 2 * red[2], red)
        self.theme("dark", "#2020ff")
        blue = middle()
        self.assertGreater(blue[2], 2 * blue[0], blue)

    def test_narrow_cards_without_webgl(self):
        self.page.set_viewport_size({"width": 320, "height": 760})
        self.page.route("https://cdn.jsdelivr.net/**", lambda r: r.abort())
        self.page.evaluate("notify('host-context-changed', {theme: 'dark'})")
        spool = {
            "color": "Red",
            "material": "PETG",
            "remaining_g": 560.3,
            "diameter_mm": 1.75,
            "initial_g": 1000,
        }
        self.result("filament", spools=[spool])
        expect(self.app.locator(".amount")).to_contain_text("560.3 g")
        self.result(
            "printer",
            name="Studio",
            loaded_spool=spool,
            status={"state": "printing", "job_file": "a" * 120, "progress": 0.35},
        )
        expect(self.app.locator(".device-info")).to_contain_text("35%")
        self.assertEqual(self.app.evaluate("document.body.scrollWidth"), 320)
        self.result("model", name="Knob", summary={"volume": "42 cm3"})
        expect(self.app.locator("#error")).to_contain_text("3D preview unavailable")
        expect(self.app.locator("#summary")).to_contain_text("42")
        self.result("queue")
        expect(self.app.locator("#status")).to_have_text("Live")
        expect(self.app.locator("#error")).to_be_hidden()
        self.assertEqual(self.app.evaluate("document.body.scrollWidth"), 320)
        self.assertEqual(self.posts, [])

    def sim(self, content, pages):
        """A simulation result. `pages` maps each variant's sha256 to its pages; {"error": text} is a failed page."""
        self.page.evaluate(
            """([structuredContent, sims]) => {
              simPages = Object.fromEntries(Object.entries(sims).map(([sha, list]) => [sha, list.map(p => p.error
                ? {isError: true, content: [{type: 'text', text: p.error}]} : {structuredContent: p})]));
              notify('tool-result', { structuredContent });
            }""",
            [content, pages],
        )

    def test_a_field_draws_its_legend_steps_and_fields(self):
        sim = {"times": [0.0, 1.0], "objects": [stress_part(temperature=True)], "fields": [STRESS, TEMPERATURE]}
        self.sim(
            sim_content("field", [variant(SHA_A)], {"field": "S_vm"}), {SHA_A: sim_pages(sim)}
        )
        expect(self.app.locator("#progress")).to_be_hidden(timeout=15000)
        expect(self.app.locator("#view canvas")).to_have_count(1)
        expect(self.app.locator("#scaleName")).to_have_text("Stress (von Mises)")
        expect(self.app.locator("#scaleMin")).to_have_text("0 MPa")
        expect(self.app.locator("#scaleMax")).to_have_text("120 MPa")
        expect(self.app.locator("#layerLabel")).to_have_text("t = 1 s (2/2)")
        self.app.get_by_role("slider").press("Home")
        expect(self.app.locator("#layerLabel")).to_have_text("t = 0 s (1/2)")
        self.app.locator("#fieldPick").select_option(label="Temperature")
        expect(self.app.locator("#scaleName")).to_have_text("Temperature")
        expect(self.app.locator("#scaleMin")).to_have_text("300 K")
        expect(self.app.locator("#scaleMax")).to_have_text("450 K")
        self.assertEqual(self.app.locator("#fieldPick option").count(), 2)

    def test_deformed_shape_switches_off_and_on(self):
        part = stress_part()
        part["displacement"] = [[0.0] * 12, [0.0, 0.0, 1.0] * 4]
        sim = {"times": [0.0, 1.0], "objects": [part], "fields": [STRESS]}
        self.sim(
            sim_content("field", [variant(SHA_A)], {"field": "S_vm", "deform": {"scale": 25.0}}),
            {SHA_A: sim_pages(sim)},
        )
        deformed = self.app.get_by_role("button", name="Deformed")
        expect(deformed).to_have_attribute("aria-pressed", "true", timeout=15000)
        expect(self.app.locator("#deformScale")).to_have_text("×25")
        deformed.click()
        expect(deformed).to_have_attribute("aria-pressed", "false")
        deformed.click()
        expect(deformed).to_have_attribute("aria-pressed", "true")

    def test_limit_mode_marks_values_over_the_limit(self):
        sim = {"times": [0.0, 1.0], "objects": [stress_part()], "fields": [STRESS]}
        display = {"field": "S_vm", "scale": {"mode": "limit", "min": None, "max": None, "limit": 50}}
        self.sim(sim_content("field", [variant(SHA_A)], display), {SHA_A: sim_pages(sim)})
        expect(self.app.locator("#scaleMax")).to_have_text("limit 50 MPa", timeout=15000)
        expect(self.app.locator("#scaleMin")).to_have_text("0 MPa")
        expect(self.app.locator("#overKey")).to_be_visible()
        expect(self.app.locator("#overText")).to_have_text("Over 50 MPa")
        expect(self.app.locator("#overKey .swatch")).to_have_css("background-color", "rgb(255, 0, 160)")

    def test_a_signed_field_is_symmetric_and_a_fixed_scale_is_as_set(self):
        part = stress_part()
        part["values"]["S_vm"][0] = [-40, -10, 20, 30]  # the field now runs from -40 to 120
        sim = {"times": [0.0, 1.0], "objects": [part], "fields": [STRESS]}
        self.sim(sim_content("field", [variant(SHA_A)], {"field": "S_vm"}), {SHA_A: sim_pages(sim)})
        expect(self.app.locator("#scaleMin")).to_have_text("-120 MPa", timeout=15000)
        expect(self.app.locator("#scaleMax")).to_have_text("120 MPa")
        fixed = {"field": "S_vm", "scale": {"mode": "fixed", "min": 0, "max": 200, "limit": None}}
        self.sim(sim_content("field", [variant(SHA_A)], fixed), {SHA_A: sim_pages(sim)})
        expect(self.app.locator("#scaleMin")).to_have_text("0 MPa", timeout=15000)
        expect(self.app.locator("#scaleMax")).to_have_text("200 MPa")
        expect(self.app.locator("#overKey")).to_be_hidden()

    def test_a_theme_change_keeps_the_simulation(self):
        sim = {"times": [0.0, 1.0], "objects": [stress_part()], "fields": [STRESS]}
        self.sim(sim_content("field", [variant(SHA_A)], {"field": "S_vm"}), {SHA_A: sim_pages(sim)})
        expect(self.app.locator("#scaleMax")).to_have_text("120 MPa", timeout=15000)
        self.theme("dark", "#2020ff")
        self.theme("light", "#0b5d4e")
        expect(self.app.locator("#view canvas")).to_have_count(1)
        expect(self.app.locator("#scaleMax")).to_have_text("120 MPa")
        expect(self.app.locator("#layerLabel")).to_have_text("t = 1 s (2/2)")

    def test_flow_draws_sections_and_streamlines(self):
        part = {"name": "walls", "role": "part", "positions": [0, 0, 0, 10, 0, 0, 0, 10, 0, 10, 10, 0],
                "triangles": [0, 1, 2, 1, 3, 2], "values": {"U": [[0, 1, 2, 3]]}}
        section = {"name": "mid", "role": "section", "positions": [5, 0, 0, 5, 10, 0, 5, 0, 10, 5, 10, 10],
                   "triangles": [0, 1, 2, 1, 3, 2], "values": {"U": [[1, 2, 3, 4]]}}
        streamlines = {"name": "streamlines", "role": "streamlines", "positions": [0, 0, 5, 10, 0, 5, 0, 10, 5, 5, 5, 5],
                       "strips": [0, 2, 4], "values": {"U": [[1, 2, 3, 4]]}}
        speed = {"name": "U", "label": "Speed", "unit": "m/s"}
        sim = {"times": [0.0], "objects": [part, section, streamlines], "fields": [speed]}
        self.sim(sim_content("flow", [variant(SHA_A)], {"field": "U"}), {SHA_A: sim_pages(sim, split=5)})
        expect(self.app.locator("#eyebrow")).to_have_text("Flow", timeout=15000)
        expect(self.app.locator("#view canvas")).to_have_count(1)
        expect(self.app.locator("#scaleMax")).to_have_text("4 m/s")
        expect(self.app.locator("#controls")).to_be_hidden()
        expect(self.app.locator("#progress")).to_be_hidden()

    def test_motion_plays_bodies_and_particles_in_time(self):
        body = {
            "name": "block",
            "shape": {"type": "box", "size": [2.0, 2.0, 2.0]},
            "poses": [v for s in range(3) for v in [5.0 * s, 0.0, 1.0, 1.0, 0.0, 0.0, 0.0]],
        }
        cloud = {
            "name": "sand",
            "radius": 0.5,
            "positions": [[float(s), 0, 0, 1, 0, 0, 2, s, 0] for s in range(3)],
        }
        sim = {"times": [0.0, 0.01, 0.02], "time_unit": "s", "bodies": [body], "particles": [cloud], "fields": []}
        self.sim(sim_content("motion", [variant(SHA_A)]), {SHA_A: sim_pages(sim)})
        expect(self.app.locator("#layerLabel")).to_have_text("t = 0.02 s (3/3)", timeout=15000)
        expect(self.app.locator("#view canvas")).to_have_count(1)
        expect(self.app.locator("#scale")).to_be_hidden()
        self.app.get_by_role("slider").press("Home")
        self.app.get_by_role("button", name="Play steps").click()
        expect(self.app.locator("#slider")).to_have_value("2", timeout=10000)
        expect(self.app.locator("#layerLabel")).to_have_text("t = 0.02 s (3/3)")
        expect(self.app.get_by_role("button", name="Play steps")).to_be_visible()

    def test_plot_draws_one_path_per_series_and_no_3d_view(self):
        series = [
            {"name": "Loading", "x_label": "Displacement", "x_unit": "mm", "y_label": "Force", "y_unit": "N",
             "x": [0, 1, 2, 3], "y": [0, 10, 15, 20]},
            {"name": "Unloading", "x_label": "Displacement", "x_unit": "mm", "y_label": "Force", "y_unit": "N",
             "x": [3, 2, 1, 0], "y": [20, 12, 6, 0]},
        ]
        self.sim(
            sim_content("plot", [variant(SHA_A)]),
            {SHA_A: sim_pages({"times": [0.0], "series": series})},
        )
        expect(self.app.locator("#plot path.series")).to_have_count(2, timeout=15000)
        expect(self.app.locator("#plot .plot-keys span")).to_have_count(2)
        expect(self.app.locator("#view canvas")).to_have_count(0)
        expect(self.app.locator("#viewWrap")).to_be_hidden()
        self.app.locator("#plot svg").hover(position={"x": 120, "y": 100})
        expect(self.app.locator("#plot .readout")).to_contain_text("Force (N)")

    def test_compare_puts_variants_side_by_side_on_one_scale(self):
        small = {"times": [0.0, 1.0], "objects": [stress_part()], "fields": [STRESS]}
        large = {"times": [0.0, 1.0], "objects": [stress_part(size=20.0, scale=2.0)], "fields": [STRESS]}
        content = sim_content("compare", [variant(SHA_A, "3 walls"), variant(SHA_B, "5 walls")], {"field": "S_vm"})
        self.sim(content, {SHA_A: sim_pages(small), SHA_B: sim_pages(large)})
        expect(self.app.locator(".sim-tag.variant")).to_have_count(2, timeout=15000)
        expect(self.app.locator(".sim-tag.variant").nth(0)).to_have_text("3 walls")
        expect(self.app.locator(".sim-tag.variant").nth(1)).to_have_text("5 walls")
        expect(self.app.locator("#scaleMax")).to_have_text("240 MPa")
        expect(self.app.locator("#bar")).to_have_count(1)
        expect(self.app.locator("#view canvas")).to_have_count(1)

    def test_summary_shows_verdict_question_and_notes(self):
        sim = {"times": [0.0], "series": [{"name": "Force", "x_label": "t", "y_label": "F", "x": [0, 1], "y": [1, 2]}],
               "notes": ["Averaged cell values to points."]}
        summary = {"question": "Does the bracket hold 50 N?", "decision": "Print it in PETG",
                   "assumptions": "Static load", "verdict": "fails", "reason": "Peak stress is above the allowable."}
        self.sim(sim_content("plot", [variant(SHA_A)], summary=summary), {SHA_A: sim_pages(sim)})
        expect(self.app.locator("#status")).to_have_text("Fails")
        expect(self.app.locator("#summary .reason")).to_have_text("Peak stress is above the allowable.")
        expect(self.app.locator("#summary")).to_contain_text("Does the bracket hold 50 N?")
        expect(self.app.locator("#summary .footnote")).to_have_text("Averaged cell values to points.")

    def test_a_failed_page_shows_retry(self):
        sim = {"times": [0.0, 1.0], "objects": [stress_part()], "fields": [STRESS]}
        pages = sim_pages(sim)
        pages[1] = {"error": "Page 1 is damaged."}
        self.sim(sim_content("field", [variant(SHA_A)], {"field": "S_vm"}), {SHA_A: pages})
        expect(self.app.locator("#error")).to_contain_text("Page 1 is damaged.", timeout=15000)
        expect(self.app.get_by_role("button", name="Retry")).to_be_visible()

    # ---- designs

    def design(self, content, **result):
        """Show a design, its text cut into pages like the server's."""
        text = json.dumps(content)
        cut = [text[i : i + 1500] for i in range(0, len(text), 1500)]
        pages = [{"text": t, "next_page": i + 1 if i + 1 < len(cut) else None} for i, t in enumerate(cut)]
        self.result("design", pages, **result)
        expect(self.app.locator("#title")).to_have_text(content["name"], timeout=15000)

    def click_middle(self, angle):
        """Look from `angle` and click the middle of the view, which is the middle of the design."""
        self.app.get_by_role("button", name=angle, exact=True).click()
        canvas = self.app.locator("canvas")
        box = canvas.bounding_box()
        canvas.click(position={"x": box["width"] / 2, "y": box["height"] / 2})

    def sent(self):
        return [m["content"][0]["text"] for m in self.page.evaluate("messages")]

    def test_a_spot_and_sizes_go_to_the_chat_as_one_request(self):
        self.design(PEG_BOARD)
        expect(self.app.get_by_role("button", name="Send")).to_be_disabled(timeout=15000)
        self.app.get_by_text("Sizes you can change").click()
        self.app.locator("#size-PEG").fill("12")
        self.app.locator("#size-WALL").fill("3")
        self.app.get_by_role("button", name="WALL 3").click()
        expect(self.app.locator("#size-WALL")).to_have_value("2.4")
        self.click_middle("Top")
        expect(self.app.locator("#pick")).to_contain_text("peg \u00b7 flat face")
        self.app.get_by_label("What should change?").fill("round this off")
        self.app.get_by_role("button", name="Send").click()
        expect(self.app.locator("#unsent")).to_have_text("Sent to the chat.")
        lines = self.sent()[0].split("\n")
        self.assertEqual(lines[:2], ['Change the design "peg_board":', "- Set `PEG` to 12 (now 10)."])
        # The peg stands upside down, so its own bottom is the top of the design.
        self.assertRegex(lines[2], r'^- On the part "peg" \(flat z=-5 facing -Z, at .*: round this off$')
        own, there = [[float(c) for c in p.split(",")] for p in re.findall(r"at \((.+?)\).*, \((.+?)\) in the design", lines[2])[0]]
        for got, wanted in zip(own + there, [0, 0, -5, 0, 0, 15]):
            self.assertAlmostEqual(got, wanted, delta=0.3)
        self.assertEqual(self.page.evaluate("messages[0].role"), "user")
        # Sent once: the next request starts empty.
        expect(self.app.locator("#chips")).to_be_hidden()
        expect(self.app.locator("#size-PEG")).to_have_value("10")
        expect(self.app.get_by_role("button", name="Send")).to_be_disabled()

    def test_a_refused_request_stays_and_can_be_copied(self):
        self.page.evaluate("refusal = 'Declined.'")
        self.design(PEG_BOARD)
        self.app.get_by_label("What should change?").fill("make it blue")
        self.app.get_by_label("What should change?").press("Enter")
        expect(self.app.locator("#unsent")).to_contain_text("Not sent: Declined.")
        expect(self.app.locator("#unsent pre")).to_have_text('Change the design "peg_board":\n- make it blue')
        expect(self.app.get_by_label("What should change?")).to_have_value("make it blue")
        expect(self.app.get_by_role("button", name="Send")).to_be_enabled()

    def test_measuring_snaps_and_gives_the_distance(self):
        self.design(design_content([brick("block", (40, 20, 10))], [{"kind": 0, "place": AT_ORIGIN}]))
        # One part: nothing to choose between, to take apart or to hide.
        expect(self.app.get_by_role("button", name="Measure")).to_be_visible(timeout=15000)
        expect(self.app.locator("#tabs")).to_be_hidden()
        expect(self.app.get_by_role("button", name="Take apart")).to_be_hidden()
        expect(self.app.locator(".part")).to_have_count(0)
        self.app.get_by_role("button", name="Measure").click()
        self.click_middle("Top")
        expect(self.app.locator("#pick")).to_contain_text("now the second point")
        self.click_middle("Front")
        expect(self.app.locator("#pick")).to_have_text("11.18 mm \u00b7 X 0 \u00b7 Y 10 \u00b7 Z 5")
        expect(self.app.locator(".sim-tag")).to_have_text("11.18 mm")

    def test_a_cut_shows_and_measures_the_inside(self):
        self.design(PEG_BOARD)
        self.app.get_by_role("button", name="Cut open").click(timeout=15000)
        expect(self.app.locator("#cutText")).to_have_text("Y = 0.0 mm")
        self.click_middle("Front")
        expect(self.app.locator("#pick")).to_contain_text("peg \u00b7 inside")
        self.app.get_by_role("button", name="Z", exact=True).click()
        expect(self.app.locator("#cutText")).to_have_text("Z = 5.0 mm")
        # Above the base only the peg was left, and that half is gone now.
        self.click_middle("Top")
        expect(self.app.locator("#pick")).to_contain_text("base")

    def test_hidden_parts_are_not_in_the_way(self):
        self.design(PEG_BOARD)
        self.app.get_by_role("button", name="Hide peg").click(timeout=15000)
        self.click_middle("Top")
        expect(self.app.locator("#pick")).to_contain_text("base")
        self.app.get_by_role("button", name="Show peg").click()
        self.click_middle("Top")
        expect(self.app.locator("#pick")).to_contain_text("peg")

    def test_moves_play_and_steps_say_what_to_do(self):
        self.page.emulate_media(reduced_motion="reduce")
        self.design(PEG_BOARD, tab="steps")
        expect(self.app.locator("#layerLabel")).to_have_text("Step 1 of 2", timeout=15000)
        expect(self.app.locator("#designPanel")).to_contain_text("Put the base down.")
        expect(self.app.locator("#designPanel")).to_contain_text("2\u00d7Glue \u00b7 any")
        expect(self.app.locator("#designPanel")).to_contain_text("2 mm hex key")
        # The peg is not there yet.
        self.click_middle("Top")
        expect(self.app.locator("#pick")).to_contain_text("base")
        self.app.get_by_role("button", name="Next step").click()
        expect(self.app.locator("#layerLabel")).to_have_text("Step 2 of 2")
        expect(self.app.locator("#designPanel")).to_contain_text("Press the peg in.")
        self.click_middle("Top")
        expect(self.app.locator("#pick")).to_contain_text("peg")

        self.app.get_by_role("button", name="How it works").click()
        expect(self.app.locator("#layerLabel")).to_have_text("Lift the peg")
        self.app.get_by_role("slider", name="Position").press("End")
        self.click_middle("Top")
        # Where the spot is in the design does not depend on the move: the agent drew it at rest.
        expect(self.app.locator("#pick")).to_contain_text(re.compile(r"peg .* 15\)$"))
        self.app.get_by_role("button", name="Turn the peg").click()
        expect(self.app.locator("#layerLabel")).to_have_text("Turn the peg")
        self.app.get_by_role("button", name="Play the move").click()
        expect(self.app.get_by_role("slider", name="Position")).to_have_value("100", timeout=15000)
        # The next result gets its own controls back.
        self.result("model", [{"positions": [0, 0, 0, 3, 0, 0, 0, 3, 0]}], name="test")
        expect(self.app.locator("#change")).to_be_hidden()
        expect(self.app.locator("#designTools")).to_be_hidden()
        expect(self.app.get_by_role("button", name="Wireframe")).to_be_visible()

    def test_a_design_is_readable_without_webgl(self):
        self.page.route("https://cdn.jsdelivr.net/**", lambda r: r.abort())
        self.design({**PEG_BOARD, "warnings": ["peg and base overlap: 4 mm3 at (0, 0, 5)"]})
        expect(self.app.locator("#error")).to_contain_text("3D preview unavailable", timeout=15000)
        expect(self.app.locator("#status")).to_have_text("Check design")
        expect(self.app.locator("#warnings")).to_contain_text("peg and base overlap")
        expect(self.app.locator(".part")).to_have_count(2)

    def test_summary_legend_and_plot_render_without_webgl(self):
        self.page.route("https://cdn.jsdelivr.net/**", lambda r: r.abort())
        series = [{"name": "Force", "x_label": "t", "y_label": "F", "x": [0, 1], "y": [1, 2]}]
        sim = {"times": [0.0, 1.0], "objects": [stress_part()], "fields": [STRESS], "series": series}
        self.sim(sim_content("field", [variant(SHA_A)], {"field": "S_vm"}), {SHA_A: sim_pages(sim)})
        expect(self.app.locator("#error")).to_contain_text("3D preview unavailable", timeout=15000)
        expect(self.app.locator("#scaleMax")).to_have_text("120 MPa")
        expect(self.app.locator("#summary")).to_contain_text("Does the bracket hold 50 N?")
        expect(self.app.locator("#plot path.series")).to_have_count(1)


class Card(Viewer):
    """The same workbench inside a saved card (every test above again), and how the card updates itself."""

    PAGE = card(WORKBENCH)
    DEPTH = 2
    NEWER = WORKBENCH.replace("'Print queue'", "'Newer queue'")

    def tick(self):
        """What the card's timer does every 30 s."""
        with self.page.expect_event("requestfinished", lambda r: "/viewer/app" in r.url):
            self.page.frames[1].evaluate("document.dispatchEvent(new Event('visibilitychange'))")

    def heading(self):
        return self.page.frame_locator("iframe").frame_locator("iframe").locator("#title")

    def test_an_old_card_opens_with_the_servers_workbench(self):
        self.current = ("newer", self.NEWER)
        self.open(self.PAGE)
        self.result("queue")
        expect(self.heading()).to_have_text("Newer queue")
        # The server's answer has no token in it; the card filled in its own.
        self.app.locator(".job .action").first.click()
        self.app.get_by_text("Bed clear, print now").click()
        expect(self.app.locator("#status")).to_have_text("Print sent")
        self.assertEqual(self.posts[0][1]["token"], "fixture")

    def test_an_open_card_updates_in_place(self):
        self.result("queue")
        expect(self.heading()).to_have_text("Print queue")
        self.page.evaluate("notify('host-context-changed', {theme: 'dark'})")
        self.current = ("newer", self.NEWER)
        self.tick()
        # The host sent the result and the theme once; the card repeats them to the new workbench.
        expect(self.heading()).to_have_text("Newer queue")
        app = self.page.frames[-1]
        expect(app.locator("#status")).to_have_text("Live")
        expect(app.locator("html")).to_have_attribute("data-theme", "dark")
        app.wait_for_function("innerHeight > 150")
        # T3 Code closes a card whose document loads twice.
        self.assertEqual(self.page.evaluate("[loads, opened]"), [1, 1])
        app.evaluate("window.kept = true")
        self.tick()
        self.assertTrue(app.evaluate("window.kept"))

    def test_a_card_in_use_waits_with_its_update(self):
        self.result("queue")
        expect(self.app.locator("#status")).to_have_text("Live")
        self.app.locator(".job .action").first.click()
        self.current = ("newer", self.NEWER)
        self.page.frames[1].evaluate("document.dispatchEvent(new Event('visibilitychange'))")
        self.page.wait_for_timeout(300)
        expect(self.app.locator(".confirm")).to_be_visible()
        self.page.frames[1].evaluate("document.activeElement.blur()")
        self.tick()
        expect(self.heading()).to_have_text("Newer queue")
        self.assertEqual(self.posts, [])

    def test_a_strange_answer_changes_nothing(self):
        self.page.route(
            "https://mock.invalid/viewer/app**",
            lambda r: r.fulfill(json={"html": "<h1>Hi"}, headers={"Access-Control-Allow-Origin": "*"}),
        )
        self.open(self.PAGE)
        self.result("queue")
        expect(self.heading()).to_have_text("Print queue")


if __name__ == "__main__":
    unittest.main()
