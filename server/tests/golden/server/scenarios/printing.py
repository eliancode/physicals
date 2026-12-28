"""Whole prints: file, start, watch, finish, fail, cancel, schedule, restart, filament."""
import datetime
import os
import signal
import time

from . import scenario
from .common import *

PRINTING = {"state": "printing", "progress": 0.0}


def settled(ctx):
    """The printer's own event for a start has been handled."""
    ctx.wait_events(lambda rows: rows[-1]["event"]["type"] == "print_progressed", "the first progress")


def events(ctx, step="event log"):
    ctx.record(step, "events", rows=ctx.events())


def at(seconds):
    return (datetime.datetime.now(datetime.timezone.utc) + datetime.timedelta(seconds=seconds)).isoformat(timespec="seconds")


def begin(ctx, rid):
    start_http(ctx)
    ctx.wait_request(rid, "running")
    settled(ctx)


def finish_as(ctx, status, rid, state):
    ctx.printer(status=status)
    ctx.wait_request(rid, state)
    ctx.http(f"request is {state}", "GET", f"/v1/print-requests/{rid}")


@scenario("print_done")
def done(ctx):
    ctx.start(sections="[print_log]\nenabled = true\nphotos = true\nphoto_every_s = 0\nagent_summary = true",
              device_config='note = "handed to the plugin"')
    spool = add_spool(ctx)
    load(ctx, spool)
    rid = file(ctx, spool_id=spool)
    ctx.tool("queue before", "queue_status", {"request_id": rid})
    plugin_log(ctx, "handshake")
    start_http(ctx, level_bed=True)
    ctx.wait_request(rid, "running")
    settled(ctx)
    plugin_log(ctx)
    ctx.http("status while printing", "GET", "/v1/devices/dev_mock/status")
    ctx.http("queue while printing", "GET", "/v1/queue")
    ctx.tool("queue_status while printing", "queue_status", {"request_id": rid})
    ctx.tool("list_devices while printing", "list_devices")
    ctx.printer(status={"state": "printing", "progress": 0.5, "layer": 10, "total_layers": 20, "remaining_s": 100})
    ctx.tool("show the running print", "show_card", {"view": "print"})
    start_http(ctx, "start while busy")
    ctx.http("load another spool while printing", "POST", f"/v1/spools/{spool}/load", {})
    ctx.http("weigh the spool in use", "POST", f"/v1/spools/{spool}/weight", {"remaining_g": 1})
    ctx.http("remove the spool in use", "DELETE", f"/v1/spools/{spool}")
    ctx.tool("remove a running print from the queue", "remove_from_queue", {"request_id": rid})
    finish_as(ctx, {"state": "finished", "progress": 1.0, "job_file": "cube.gcode"}, rid, "done")
    ctx.tool("show the finished print", "show_card", {"view": "print"})
    ctx.wait("the observation", lambda: ctx.read("data/observations.jsonl"))
    ctx.wait("the print log", lambda: ctx.read("data/print-log.jsonl"))
    ctx.http("spool charged", "GET", "/v1/spools")
    ctx.http("history", "GET", f"/v1/spools/{spool}/history")
    ctx.tool("spool_history", "spool_history", {"spool_id": spool})
    ctx.tool("recall", "recall_observations")
    ctx.log_of("print log", "data/print-log.jsonl")
    ctx.http("cancel a done print", "POST", f"/v1/print-requests/{rid}/cancel")
    ctx.tool("remove a done print", "remove_from_queue", {"request_id": rid})
    summary = {"print_request_id": rid, "came_out": "flawed", "text": "PLA cube, 20 layers.", "person_said": " a bit small ",
               "measurements": [{"what": "width", "designed_mm": 20, "measured_mm": 19.87, "with": "calipers"},
                                {"what": "height", "measured_mm": 4}]}
    ctx.tool("summary", "record_print_summary", summary)
    for name, over in [("bad id", {"print_request_id": "x"}), ("not in the log", {"print_request_id": "preq_zz"}),
                       ("blank text", {"text": " "}), ("long text", {"text": "x" * 801}), ("long said", {"person_said": "x" * 501}),
                       ("blank what", {"measurements": [{"what": " ", "measured_mm": 1}]}),
                       ("zero mm", {"measurements": [{"what": "a", "measured_mm": 0}]}),
                       ("huge design", {"measurements": [{"what": "a", "measured_mm": 1, "designed_mm": 5001}]}),
                       ("too many", {"measurements": [{"what": "a", "measured_mm": 1}] * 21}),
                       ("unknown field", {"zz": 1})]:
        ctx.tool(f"summary: {name}", "record_print_summary", {**summary, **over})
    ctx.tool("outcome observation", "record_observation", {"kind": "print", "text": "Came out fine", "print_request_id": rid})
    ctx.cli("print-log table", ["print-log", "--config", "@server.toml"])
    ctx.cli("print-log json", ["print-log", "--json", "--config", "@server.toml"])
    folders = ctx.path("data/print-log")
    for folder in sorted(os.listdir(folders)):
        ctx.record("print folder", "files", names=sorted(os.listdir(os.path.join(folders, folder))),
                   folder=folder, print_md=ctx.read(f"data/print-log/{folder}/print.md").decode())
    events(ctx)


def outcome(name, status, state):
    def run(ctx):
        ctx.start()
        spool = add_spool(ctx)
        load(ctx, spool)
        rid = file(ctx, spool_id=spool)
        begin(ctx, rid)
        status_now = dict(status)
        reach = status_now.pop("_reach", 0.3)
        ctx.printer(status={"state": "printing", "progress": reach, "layer": 6, "total_layers": 20})
        ctx.wait_events(lambda rows: any(r["event"]["type"] == "print_progressed" and r["event"]["reach"]["progress"] == reach
                                         for r in rows), "progress")
        ctx.tool("card while printing", "show_card", {"view": "print"})
        finish_as(ctx, status_now, rid, state)
        ctx.http("filament charged", "GET", f"/v1/spools/{spool}/history")
        ctx.tool("recall", "recall_observations")
        events(ctx)
    scenario(name)(run)


outcome("print_printer_error", {"state": "error", "message": "nozzle clog"}, "failed")
outcome("print_stopped_on_printer", {"state": "finished", "job_cancelled": True}, "cancelled")
outcome("print_idle_early", {"state": "idle"}, "failed")
outcome("print_idle_late_is_done", {"_reach": 0.99, "state": "idle"}, "done")


@scenario("print_cancel_and_remove")
def cancel(ctx):
    ctx.start(extra=["start_print"])
    spool = add_spool(ctx)
    load(ctx, spool)
    a = file(ctx, title="First", spool_id=spool)
    b = file(ctx, title="Second")
    c = file(ctx, title="Third", file_name="third")
    ctx.wait("staged", lambda: len(ctx.get_json("/v1/queue")["on_printer"]) == 3)
    ctx.tool("queue staged on the printer", "queue_status")
    plugin_log(ctx, "staged files")
    ctx.tool("reorder", "reorder_queue", {"order": [c, a, b]})
    ctx.tool("reorder twice the same id", "reorder_queue", {"order": [c, c]})
    ctx.tool("reorder missing", "reorder_queue", {"order": [c]})
    ctx.tool("remove", "remove_from_queue", {"request_id": c})
    ctx.tool("remove again", "remove_from_queue", {"request_id": c})
    ctx.tool("remove unknown", "remove_from_queue", {"request_id": "preq_nope"})
    ctx.tool("cancel unknown", "cancel_print", {"request_id": "preq_nope"})
    ctx.tool("start unconfirmed", "start_print", {"request_id": a, "bed_clear": False, "filament_loaded": True})
    ctx.tool("start unknown", "start_print", {"request_id": "preq_nope", "bed_clear": True, "filament_loaded": True})
    ctx.tool("start removed", "start_print", {"request_id": c, "bed_clear": True, "filament_loaded": True})
    ctx.tool("start", "start_print", {"request_id": a, "bed_clear": True, "filament_loaded": True})
    settled(ctx)
    ctx.tool("start another while busy", "start_print", {"request_id": b, "bed_clear": True, "filament_loaded": True})
    ctx.printer(status={"state": "printing", "progress": 0.4})
    time.sleep(0.5)
    ctx.printer()
    # Cancelling a running print asks on the desktop about the next one. Whether the stub has written that down by the
    # end of the scenario is chance, so it is taken away here; desktop_prompt covers the prompt.
    os.remove(ctx.path("bin", "notify-send"))
    ctx.tool("cancel running", "cancel_print", {"request_id": a})
    ctx.wait_device("idle")
    ctx.tool("cancel cancelled", "cancel_print", {"request_id": a})
    plugin_log(ctx)
    ctx.http("history", "GET", f"/v1/spools/{spool}/history")
    ctx.tool("cancel queued through cancel_print", "cancel_print", {"request_id": b})
    ctx.log_of("desktop notifications", "notify.log")


@scenario("print_stop_not_confirmed")
def stop_fails(ctx):
    ctx.start()
    rid = file(ctx)
    begin(ctx, rid)
    ctx.printer(fail={"stop": {"kind": "other", "message": "motor stuck"}})
    ctx.http("cancel, the printer does not stop", "POST", f"/v1/print-requests/{rid}/cancel")


@scenario("print_start_problems")
def problems(ctx):
    ctx.start()
    petg = add_spool(ctx, material="PETG", color="red")
    rid = file(ctx)
    load(ctx, petg)
    start_http(ctx, "the loaded spool is another material")
    ctx.http("unload", "POST", f"/v1/spools/{petg}/load", {})
    pla = add_spool(ctx, grams=20)
    load(ctx, pla)
    plugin_log(ctx, "handshake")
    for name, control in [("printer offline", {"status": {"state": "offline"}}), ("printer printing", {"status": {"state": "printing"}})]:
        ctx.printer(**control)
        start_http(ctx, name)
        ctx.printer()
        ctx.wait_device("idle")
    for name, control in [("status fails", {"fail": {"status": {"kind": "other", "message": "no"}}}),
                          ("upload refused", {"fail": {"upload": {"kind": "refused", "message": "disk full"}}}),
                          ("upload unreachable", {"fail": {"upload": {"kind": "unreachable", "message": "cable"}}}),
                          ("start refused", {"fail": {"start": {"kind": "refused", "message": "door open"}}})]:
        ctx.printer(**control)
        start_http(ctx, name)
        ctx.printer()
        ctx.http(f"after: {name}", "GET", f"/v1/print-requests/{rid}")
    plugin_log(ctx)
    ctx.printer(fail={"start": {"kind": "other", "message": "exploded"}})
    start_http(ctx, "start fails for another reason")
    ctx.printer()
    ctx.http("the request failed", "GET", f"/v1/print-requests/{rid}")
    big = file(ctx, file_name="again")
    spooled = file(ctx, file_name="spooled", spool_id=pla)
    ctx.http("reorder", "POST", "/v1/queue/reorder", {"order": [spooled, big]})
    ctx.http("weigh the spool low", "POST", f"/v1/spools/{pla}/weight", {"remaining_g": 1})
    start_http(ctx, "not enough filament left on the expected spool")
    ctx.tool("filing for a spool with too little left", "file_print_request", filing(ctx, spool_id=pla))
    ctx.http("weigh it back", "POST", f"/v1/spools/{pla}/weight", {"remaining_g": 20})
    ctx.http("unload it", "POST", f"/v1/spools/{pla}/load", {})
    start_http(ctx, "the expected spool is not loaded")
    ctx.http("remove it", "DELETE", f"/v1/spools/{pla}")
    start_http(ctx, "the expected spool was removed")
    ctx.tool("start_print without the capability", "start_print", {"request_id": big, "bed_clear": True, "filament_loaded": True})
    events(ctx)


@scenario("print_gcode_changed_on_disk")
def tampered(ctx):
    ctx.start()
    rid = file(ctx)
    sha = ctx.get_json(f"/v1/print-requests/{rid}")["gcode"]["sha256"]
    ctx.write(f"data/blobs/{sha[:2]}/{sha[2:]}", b"G28\n")
    start_http(ctx, "stored file changed")
    os.remove(ctx.path(f"data/blobs/{sha[:2]}/{sha[2:]}"))
    start_http(ctx, "stored file gone")


@scenario("print_started_on_the_printer")
def on_screen(ctx):
    ctx.start(sections="[print_log]\nenabled = true")
    rid = file(ctx)
    ctx.printer(status={"state": "printing", "job_file": "/local/cube.gcode", "progress": 0.1})
    ctx.wait_request(rid, "running")
    ctx.http("it is running", "GET", f"/v1/print-requests/{rid}")
    finish_as(ctx, {"state": "finished"}, rid, "done")
    events(ctx)


@scenario("desktop_prompt")
def prompt(ctx):
    ctx.start(extra=["start_print"])
    a = file(ctx, title="One <&>")
    b = file(ctx, title="Two")
    ctx.wait("staged", lambda: len(ctx.get_json("/v1/queue")["on_printer"]) == 2)
    begin(ctx, a)
    ctx.write("notify.answer", "start\n")
    ctx.printer(status={"state": "finished"})
    ctx.wait_request(b, "running")
    ctx.printer()
    ctx.wait_events(lambda rows: any(r["event"]["type"] == "print_request_moved" and r["event"]["to"] == "running"
                                     and r["event"]["request_id"] == b for r in rows), "the second print")
    ctx.log_of("notifications", "notify.log", True)
    ctx.printer(status={"state": "error", "message": "out of filament <b>"})
    ctx.wait_request(b, "failed")
    ctx.wait("the failure notice", lambda: ctx.read("notify.log"))
    ctx.log_of("notification of a failure with nothing next", "notify.log", True)


@scenario("desktop_prompt_off")
def prompt_off(ctx):
    ctx.start(extra=["start_print"], sections="[notify]\ndesktop = false\nt3_cli = 5")
    a = file(ctx)
    file(ctx, title="Two")
    ctx.wait("staged", lambda: len(ctx.get_json("/v1/queue")["on_printer"]) == 2)
    begin(ctx, a)
    ctx.printer(status={"state": "finished"})
    ctx.wait_request(a, "done")
    time.sleep(1)
    ctx.log_of("no notifications", "notify.log")


@scenario("scheduled_start")
def scheduled(ctx):
    ctx.start(extra=["start_print"])
    a = file(ctx)
    b = file(ctx, title="Two")
    ctx.wait("staged", lambda: len(ctx.get_json("/v1/queue")["on_printer"]) == 2)
    yes = {"bed_clear": True, "filament_loaded": True}
    for name, when in [("not a time", "7 o'clock"), ("no offset", "2026-12-11T07:00:00"), ("past", "2020-01-01T00:00:00+00:00"),
                       ("too far", at(49 * 3600))]:
        ctx.tool(f"schedule: {name}", "start_print", {"request_id": a, **yes, "not_before": when})
    ctx.tool("schedule in an hour", "start_print", {"request_id": a, **yes, "not_before": at(3600), "level_bed": True})
    ctx.tool("queue shows it", "queue_status")
    ctx.http("queue over HTTP", "GET", "/v1/queue")
    ctx.tool("unschedule", "unschedule_print", {"device_id": "dev_mock"})
    ctx.tool("unschedule again", "unschedule_print", {"device_id": "dev_mock"})
    ctx.tool("schedule again", "start_print", {"request_id": a, **yes, "not_before": at(3600)})
    ctx.tool("schedule the other instead", "start_print", {"request_id": b, **yes, "not_before": at(3600)})
    ctx.tool("remove the scheduled one", "remove_from_queue", {"request_id": b})
    ctx.http("schedule is gone", "GET", "/v1/queue")
    ctx.tool("schedule, then the printer is used", "start_print", {"request_id": a, **yes, "not_before": at(3600)})
    ctx.printer(status={"state": "printing", "job_file": "someone-elses.gcode"})
    ctx.wait("dropped", lambda: not ctx.get_json("/v1/queue")["scheduled"])
    ctx.tool("schedule while the printer is busy", "start_print", {"request_id": a, **yes, "not_before": at(3600)})
    ctx.printer()
    ctx.wait_device("idle")
    ctx.wait("the notice", lambda: ctx.read("notify.log"))
    ctx.log_of("notifications", "notify.log", True)
    plugin_log(ctx, "so far")
    ctx.tool("schedule in a few seconds", "start_print", {"request_id": a, **yes, "not_before": at(3)})
    ctx.wait_request(a, "running", 30)
    settled(ctx)
    ctx.http("running by itself", "GET", "/v1/queue")
    plugin_log(ctx)
    events(ctx)


@scenario("restart_keeps_everything")
def restart(ctx):
    ctx.start(extra=["start_print"])
    spool = add_spool(ctx)
    load(ctx, spool)
    a = file(ctx, spool_id=spool)
    b = file(ctx, title="Two")
    ctx.wait("staged", lambda: len(ctx.get_json("/v1/queue")["on_printer"]) == 2)
    ctx.tool("schedule", "start_print", {"request_id": b, "bed_clear": True, "filament_loaded": True, "not_before": at(7200)})
    token = ctx.read("data/viewer-token")
    ctx.record("SIGTERM", "stop", exit=ctx.stop(signal.SIGTERM))
    ctx.start(extra=[])
    ctx.http("restarted without start_print: schedule dropped", "GET", "/v1/queue")
    ctx.stop()
    ctx.start(extra=["start_print"])
    ctx.record("card token kept", "check", same=ctx.read("data/viewer-token") == token, length=len(token),
               mode=oct(os.stat(ctx.path("data/viewer-token")).st_mode & 0o777))
    ctx.http("spools survive", "GET", "/v1/spools")
    events(ctx)


@scenario("restart_mid_print")
def mid_print(ctx):
    ctx.start()
    spool = add_spool(ctx)
    load(ctx, spool)
    a = file(ctx, spool_id=spool)
    begin(ctx, a)
    ctx.printer(status={"state": "printing", "progress": 0.6, "layer": 12, "total_layers": 20})
    ctx.wait_events(lambda rows: any(r["event"]["type"] == "print_progressed" and r["event"]["reach"]["progress"] == 0.6
                                     for r in rows), "progress")
    ctx.record("SIGKILL", "stop", exit=ctx.stop(signal.SIGKILL))
    # The plugin starts afresh and is idle; the control file still says printing.
    ctx.start()
    ctx.http("still running", "GET", f"/v1/print-requests/{a}")
    ctx.printer(status={"state": "finished"})
    ctx.wait_request(a, "done")
    ctx.http("done after the restart", "GET", f"/v1/print-requests/{a}")
    ctx.http("charged once", "GET", f"/v1/spools/{spool}/history")
    events(ctx)


@scenario("restart_while_sending")
def mid_upload(ctx):
    import threading
    ctx.start()
    a = file(ctx)
    ctx.printer(hang=["upload"])
    threading.Thread(target=lambda: _quiet(ctx), daemon=True).start()
    ctx.wait_request(a, "armed")
    ctx.http("armed", "GET", f"/v1/print-requests/{a}")
    ctx.http("cancel a second request while armed", "POST", f"/v1/print-requests/preq_nope/cancel")
    ctx.stop(signal.SIGKILL)
    ctx.printer()
    ctx.start()
    ctx.http("failed on restart", "GET", f"/v1/print-requests/{a}")
    events(ctx)


def _quiet(ctx):
    try:
        ctx.request("POST", "/v1/devices/dev_mock/start-next", b'{"bed_clear":true,"filament_loaded":true}',
                    {"Content-Type": "application/json"})
    except Exception:
        pass


@scenario("cancel_while_sending")
def cancel_armed(ctx):
    ctx.start(plugin_opts="upload_timeout_ms = 3000")
    a = file(ctx)
    ctx.printer(hang=["upload"])
    result = {}
    import threading
    t = threading.Thread(target=lambda: result.update(r=ctx.request(
        "POST", "/v1/devices/dev_mock/start-next", b'{"bed_clear":true,"filament_loaded":true}', {"Content-Type": "application/json"})))
    t.start()
    ctx.wait_request(a, "armed")
    ctx.http("cancel while armed", "POST", f"/v1/print-requests/{a}/cancel")
    t.join()
    r = result["r"]
    ctx.record("the start that was waiting", "http-late", status=r.status, body=r.json)


@scenario("time_lapse")
def time_lapse(ctx):
    ctx.start(extra=ALL)
    ctx.tool("filed for a printer without time-lapse", "file_print_request", filing(ctx, time_lapse=True))
    ctx.stop()
    ctx.printer(profile={"time_lapse": True})
    ctx.start(extra=ALL)
    ctx.tool("a plugin cannot offer time-lapses", "file_print_request", filing(ctx, time_lapse=True))
    a = file(ctx)
    ctx.tool("export a print without time-lapse", "export_time_lapse", {"request_id": a, "folder": ctx.path("project")})
    ctx.tool("export unknown", "export_time_lapse", {"request_id": "preq_nope", "folder": ctx.path("project")})


@scenario("print_log_off")
def log_off(ctx):
    ctx.start()
    a = file(ctx)
    begin(ctx, a)
    finish_as(ctx, {"state": "finished"}, a, "done")
    ctx.wait("the observation", lambda: ctx.read("data/observations.jsonl"))
    ctx.record("nothing logged", "check", log=os.path.exists(ctx.path("data/print-log.jsonl")))
    ctx.cli("print-log", ["print-log", "--config", "@server.toml"])
