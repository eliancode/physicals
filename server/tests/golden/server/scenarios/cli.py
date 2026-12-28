import json
import os
import socket

from . import scenario
from .common import *


@scenario("cli_help_and_arguments")
def help(ctx):
    ctx.cli("version", ["--version"])
    for args in [[], ["help"], ["--help"], ["-h"], ["run", "--help"], ["health", "--help"], ["doctor", "--help"],
                 ["allow-roots", "--help"], ["print-schema", "--help"], ["print-log", "--help"], ["sim", "--help"],
                 ["help", "run"], ["help", "nope"], ["nope"], ["--nope"], ["run", "--nope"], ["run", "--config"],
                 ["run", "extra"], ["doctor", "--config"], ["print-log", "--json=1"], ["print-schema", "x"],
                 ["health", "--url"], ["sim"], ["sim", "nope"], ["sim", "info"], ["sim", "install"]]:
        ctx.cli(" ".join(args) or "(no arguments)", args)


@scenario("cli_print_schema")
def schema(ctx):
    ctx.cli("print-schema", ["print-schema"])


@scenario("cli_health")
def health(ctx):
    ctx.start()
    url = f"http://127.0.0.1:{ctx.port}/health"
    ctx.cli("from the config", ["health", "--config", "@server.toml"])
    ctx.cli("with a url", ["health", "--url", url])
    ctx.cli("not a health report", ["health", "--url", f"http://127.0.0.1:{ctx.port}/api/versions"])
    ctx.cli("a 404", ["health", "--url", f"http://127.0.0.1:{ctx.port}/nope"])
    ctx.cli("not a url", ["health", "--url", "not a url"])
    ctx.printer(status={"state": "offline"})
    ctx.wait_device("offline")  # or the event count in the report depends on timing
    ctx.cli("unreachable printer", ["health", "--url", url])
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        closed = s.getsockname()[1]
    ctx.literals.append((f"127.0.0.1:{closed}", "127.0.0.1:<CLOSED>"))
    ctx.cli("nothing listening", ["health", "--url", f"http://127.0.0.1:{closed}/health"])
    ctx.stop()
    ctx.start(printer=False, devices=False)
    ctx.cli("no printers", ["health", "--url", url])


@scenario("cli_doctor")
def doctor(ctx):
    ctx.config()
    ctx.cli("all good", ["doctor", "--config", "@server.toml"])
    ctx.cli("by environment", ["doctor"], env={"PHYSICAL_CONFIG": ctx.path("server.toml")})
    ctx.cli("no config file: defaults", ["doctor"])
    ctx.cli("explicit file missing", ["doctor", "--config", "@nope.toml"])
    ctx.cli("environment file missing", ["doctor"], env={"PHYSICAL_CONFIG": ctx.path("nope.toml")})
    ctx.write("server.toml", "nonsense")
    ctx.cli("broken file", ["doctor", "--config", "@server.toml"])
    ctx.config(mode="ask", extra=["camera", "start_print"], top="tailscale = true",
               sections='[print_log]\nenabled = true\nphotos = true\nshow_photos_to_agent = true\nagent_summary = true')
    ctx.cli("tailscale, print log, extras", ["doctor", "--config", "@server.toml"])
    ctx.write("tailscale.out", "nonsense\n")
    ctx.cli("tailscale prints nonsense", ["doctor", "--config", "@server.toml"])
    ctx.write("tailscale.out", "0.0.0.0\n")
    ctx.cli("tailscale prints every address", ["doctor", "--config", "@server.toml"])
    ctx.write("tailscale.fail", "")
    ctx.cli("tailscale fails", ["doctor", "--config", "@server.toml"])
    os.remove(ctx.path("bin/tailscale"))
    ctx.cli("tailscale missing", ["doctor", "--config", "@server.toml"])
    for every, photos in [(0, "true"), (10, "false")]:
        ctx.config(sections=f'[print_log]\nenabled = true\nphotos = {photos}\nphoto_every_s = {every}')
        ctx.cli(f"print log photos={photos} every={every}", ["doctor", "--config", "@server.toml"])
    os.makedirs(ctx.path("data/print-log/2026-01-01_x/photos"))
    os.utime(ctx.path("data/print-log/2026-01-01_x/photos"), (1, 1))
    ctx.config(sections='[print_log]\nenabled = true\nphotos = true')
    ctx.cli("last print has no photos", ["doctor", "--config", "@server.toml"])
    text = open(ctx.config(sections="")).read()
    text = text.replace(f'{HERE}/stubs/orca', "/nope/orca").replace(f'{HERE}/stubs/cad.py', "/nope/cad")
    text = text.replace(f'{HERE}/stubs/physical-cad', "/nope/cad")
    text = text.replace(f'roots = ["{ctx.path("project")}"]', 'roots = ["/nope/root"]')
    ctx.write("server.toml", text)
    ctx.cli("missing tools and roots", ["doctor", "--config", "@server.toml"])
    ctx.write("server.toml", text.replace('roots = ["/nope/root"]', "roots = []").replace(f'{ctx.path("data")}', "/proc/nope"))
    ctx.cli("no roots, data not writable", ["doctor", "--config", "@server.toml"])
    ctx.config()
    ctx.write("systemctl.out", "LoadState=loaded\nProtectHome=read-only\nProtectSystem=strict\nReadWritePaths=-/somewhere\n")
    ctx.cli("the service may not write the roots", ["doctor", "--config", "@server.toml"])
    ctx.config(sections='[print_log]\nenabled = true')
    ctx.cli("the service may not write the print log", ["doctor", "--config", "@server.toml"])
    ctx.write("systemctl.out", f"LoadState=loaded\nProtectHome=read-only\nProtectSystem=strict\nReadWritePaths=-{ctx.tmp}\n")
    ctx.cli("the service may write", ["doctor", "--config", "@server.toml"])


@scenario("cli_doctor_sims")
def doctor_sims(ctx):
    from .sims import fake_calculix
    ctx.config()
    fake_calculix(ctx)
    os.makedirs(ctx.path("data/sims/envs/gmsh"))
    ctx.cli("one installed, one broken", ["doctor", "--config", "@server.toml"])
    receipt = ctx.path("data/sims/envs/calculix/.physical-sim.json")
    data = json.loads(open(receipt).read())
    data["catalog_version"] = "2.0"
    ctx.write("data/sims/envs/calculix/.physical-sim.json", json.dumps(data))
    ctx.cli("outdated", ["doctor", "--config", "@server.toml"])


@scenario("cli_allow_roots")
def allow_roots(ctx):
    conf = "xdg/systemd/user/physical-server.service.d/roots.conf"
    ctx.config()
    ctx.cli("allow-roots", ["allow-roots", "--config", "@server.toml"])
    ctx.record("drop-in", "file", text=ctx.read(conf).decode())
    ctx.log_of("systemctl calls", "systemctl.log", True)
    text = open(ctx.config(sections='[print_log]\nenabled = true\nfolder = "~/my prints"')).read()
    ctx.write("server.toml", text.replace(f'roots = ["{ctx.path("project")}"]', r'''roots = ["/a b", '/q"uote', '/back\slash', "/per%cent", "~/x"]'''))
    ctx.cli("odd names and the print log folder", ["allow-roots", "--config", "@server.toml"])
    ctx.record("drop-in", "file", text=ctx.read(conf).decode(),
               folder_mode=oct(os.stat(ctx.path("home/my prints")).st_mode & 0o777))
    ctx.write("systemctl.fail", "")
    ctx.cli("daemon-reload fails", ["allow-roots", "--config", "@server.toml"])
    ctx.write("server.toml", 'roots = ["relative"]\n')
    ctx.cli("relative root", ["allow-roots", "--config", "@server.toml"])
    ctx.write("server.toml", "nonsense")
    ctx.cli("broken config", ["allow-roots", "--config", "@server.toml"])
    ctx.cli("missing config", ["allow-roots", "--config", "@nope.toml"])


@scenario("cli_print_log")
def print_log(ctx):
    ctx.write("server.toml", f'data_dir = "{ctx.path("data")}"\n')
    ctx.cli("off", ["print-log", "--config", "@server.toml"])
    ctx.cli("off, json", ["print-log", "--json", "--config", "@server.toml"])
    ctx.cli("no config file", ["print-log"])
    ctx.cli("missing config", ["print-log", "--config", "@nope.toml"])
    ctx.write("server.toml", f'data_dir = "{ctx.path("data")}"\n[print_log]\nenabled = true\n')
    ctx.cli("on and empty", ["print-log", "--config", "@server.toml"])
    record = {"type": "print", "at": "2026-01-02T03:04:05+00:00", "request_id": "preq_one", "title": "A very long title that will be cut off here",
              "file_name": "a.gcode", "outcome": "failed", "reason": "it broke"}
    ctx.write("data/print-log.jsonl", "junk\n" + json.dumps({"kind": "outcome", "request_id": "preq_gone", "text": "ok", "at": 1767323045000}) + "\n")
    ctx.cli("junk lines", ["print-log", "--config", "@server.toml"])
    ctx.cli("junk lines, json", ["print-log", "--json", "--config", "@server.toml"])
    os.remove(ctx.path("data/print-log.jsonl"))
    os.makedirs(ctx.path("data/print-log.jsonl"))
    ctx.cli("unreadable", ["print-log", "--config", "@server.toml"])


@scenario("cli_sim_reads")
def sim_reads(ctx):
    ctx.config()
    cfg = ["--config", "@server.toml"]
    ctx.cli("list", ["sim", "list", *cfg])
    ctx.cli("runs", ["sim", "runs", *cfg])
    ctx.cli("info unknown", ["sim", "info", "nope", *cfg])
    ctx.cli("status unknown", ["sim", "status", "run_nope", *cfg])


@scenario("cli_run_failures")
def run_failures(ctx):
    ctx.config()
    with socket.socket() as s:
        s.bind(("127.0.0.1", ctx.port))
        s.listen()
        ctx.cli("port in use", ["run", "--config", "@server.toml"], stdout=False)
    ctx.config(top="tailscale = true")
    ctx.write("tailscale.out", "nonsense\n")
    ctx.cli("tailscale nonsense", ["run", "--config", "@server.toml"], stdout=False)
    ctx.write("tailscale.fail", "")
    ctx.cli("tailscale fails", ["run", "--config", "@server.toml"], stdout=False)
    os.remove(ctx.path("bin/tailscale"))
    ctx.cli("tailscale missing", ["run", "--config", "@server.toml"], stdout=False)
    ctx.cli("missing config", ["run", "--config", "@nope.toml"], stdout=False)
    ctx.cli("missing config by environment", ["run"], env={"PHYSICAL_CONFIG": ctx.path("nope.toml")}, stdout=False)
    ctx.cli("config is a folder", ["run", "--config", "@project"], stdout=False)
    ctx.write("server.toml", f'listen = "127.0.0.1:{ctx.port}"\ndata_dir = "/proc/nope"\n')
    ctx.cli("data folder not writable", ["run", "--config", "@server.toml"], stdout=False)
    ctx.write("server.toml", f'listen = "127.0.0.1:{ctx.port}"\ndata_dir = "{ctx.path("data")}"\n')
    for name in os.listdir(ctx.path("data")):  # a left-over -wal file would repair the garbage below
        if name.startswith("events.sqlite"):
            os.remove(ctx.path("data", name))
    ctx.write("data/events.sqlite", "this is not a database, it only looks like one" * 100)
    ctx.cli("event log is not a database", ["run", "--config", "@server.toml"], stdout=False)
