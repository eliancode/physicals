"""Config files. `doctor` shows what was read, or the error; `run` shows the error of the broken ones on stderr.
`run` is only ever given files that must be refused."""
import os

from . import scenario
from .common import *

GOOD = {
    "empty": "",
    "comments only": "# nothing\n",
    "listen ipv6": 'listen = "[::1]:9000"',
    "listen another address": 'listen = "10.1.2.3:80"',
    "tailscale false": "tailscale = false",
    "data_dir home": 'data_dir = "~/d"',
    "roots empty": "roots = []",
    "roots home": 'roots = ["~", "~/a", "relative"]',
    "mode ask": '[permissions]\nmode = "ask"',
    "mode design": '[permissions]\nmode = "design"',
    "every extra": '[permissions]\nextra = ["read_workspace","write_workspace","run_cad","slice","simulate","read_devices","request_print","manage_filament","start_print","camera","feedback","memory"]',
    "extra twice": '[permissions]\nextra = ["camera","camera"]',
    "device with config": '[[devices]]\nid = "dev_a"\ndriver = "elegoo-cc2"\n[devices.config]\nhost = "192.0.2.1"\naccess_code_file = "~/code"',
    "two devices and a plugin": '[[devices]]\nid = "a"\nname = "A"\ndriver = "x"\n[[devices]]\nid = "b"\ndriver = "x"\n[[plugins]]\nid = "x"\ncommand = ["~/bin/p", "-v"]\nworking_dir = "~"\nenv = { A = "1" }\ncall_timeout_ms = 1\nupload_timeout_ms = 2\nrestart_backoff_ms = 3\nrestart_backoff_max_ms = 4\ninline_upload_max_bytes = 5',
    "sims": '[sims]\ndir = "~/s"\nmax_parallel_runs = 16',
    "notify with old key": '[notify]\ndesktop = false\nnotify_send = "~/n"\nt3_cli = "/x"',
    "slicer and cad": '[slicer]\norca_path = "~/o"\n[cad]\npython = "~/p"\nscript = "~/s.py"',
    "model name with symbols": '[print_log]\nsummary_model = "a.b_c-d:e/f[1]@2"',
}

BAD = {
    "not toml": "this is not toml",
    "unterminated string": 'listen = "127.0.0.1:1',
    "duplicate key": "tailscale = true\ntailscale = false",
    "unknown key": "colour = 1",
    "unknown key in permissions": "[permissions]\nmod = 1",
    "unknown section": "[printer]\nx = 1",
    "listen not an address": 'listen = "localhost:80"',
    "listen without port": 'listen = "127.0.0.1"',
    "listen number": "listen = 7878",
    "listen everything": 'listen = "0.0.0.0:80"',
    "listen everything v6": 'listen = "[::]:80"',
    "tailscale string": 'tailscale = "yes"',
    "data_dir relative": 'data_dir = "data"',
    "data_dir other user": 'data_dir = "~bob/data"',
    "roots not a list": 'roots = "/a"',
    "mode unknown": '[permissions]\nmode = "yolo"',
    "extra unknown": '[permissions]\nextra = ["fly"]',
    "extra not a list": '[permissions]\nextra = "camera"',
    "device without id": '[[devices]]\ndriver = "x"',
    "device without driver": '[[devices]]\nid = "a"',
    "device empty id": '[[devices]]\nid = " "\ndriver = "x"',
    "device empty driver": '[[devices]]\nid = "a"\ndriver = ""',
    "device twice": '[[devices]]\nid = "a"\ndriver = "x"\n[[devices]]\nid = "a"\ndriver = "y"',
    "device config not a table": '[[devices]]\nid = "a"\ndriver = "x"\nconfig = 5',
    "device unknown key": '[[devices]]\nid = "a"\ndriver = "x"\nhost = "h"',
    "devices not a list": '[devices]\nid = "a"',
    "plugin without command": '[[plugins]]\nid = "p"',
    "plugin empty command": '[[plugins]]\nid = "p"\ncommand = []',
    "plugin blank program": '[[plugins]]\nid = "p"\ncommand = [" "]',
    "plugin empty id": '[[plugins]]\nid = ""\ncommand = ["x"]',
    "plugin twice": '[[plugins]]\nid = "p"\ncommand = ["x"]\n[[plugins]]\nid = "p"\ncommand = ["x"]',
    "plugin negative timeout": '[[plugins]]\nid = "p"\ncommand = ["x"]\ncall_timeout_ms = -1',
    "sims dir relative": '[sims]\ndir = "x"',
    "sims zero": "[sims]\nmax_parallel_runs = 0",
    "sims seventeen": "[sims]\nmax_parallel_runs = 17",
    "sims float": "[sims]\nmax_parallel_runs = 1.5",
    "print log folder relative": '[print_log]\nfolder = "x"',
    "summary model empty": '[print_log]\nsummary_model = ""',
    "summary model with space": '[print_log]\nsummary_model = "a b"',
    "summary model long": '[print_log]\nsummary_model = "' + "a" * 61 + '"',
    "photo interval negative": "[print_log]\nphoto_every_s = -1",
    "print log unknown": "[print_log]\nphoto = true",
    "slicer unknown": "[slicer]\npath = 1",
    "cad unknown": "[cad]\nworker = 1",
    "notify unknown": "[notify]\nphone = 1",
    "not utf-8": b"\xff\xfe",
}


@scenario("config_good")
def good(ctx):
    for name, text in GOOD.items():
        ctx.write("c.toml", text + "\n")
        ctx.cli(name, ["doctor", "--config", "@c.toml"])


@scenario("config_broken")
def bad(ctx):
    for name, text in BAD.items():
        ctx.write("c.toml", text if isinstance(text, bytes) else text + "\n")
        ctx.cli(f"{name} (doctor)", ["doctor", "--config", "@c.toml"])
        ctx.cli(f"{name} (run)", ["run", "--config", "@c.toml"], stdout=False)


@scenario("config_paths")
def paths(ctx):
    ctx.write("xdg/physical-tools/server.toml", '[permissions]\nmode = "ask"\n')
    ctx.cli("XDG_CONFIG_HOME", ["doctor"])
    ctx.write("home/.config/physical-tools/server.toml", '[permissions]\nmode = "design"\n')
    ctx.cli("HOME/.config when XDG_CONFIG_HOME is empty", ["doctor"], env={"XDG_CONFIG_HOME": ""})
    ctx.write("home/env.toml", '[permissions]\nextra = ["camera"]\n')
    ctx.cli("PHYSICAL_CONFIG with ~", ["doctor"], env={"PHYSICAL_CONFIG": "~/env.toml"})
    ctx.cli("--config wins", ["doctor", "--config", "@xdg/physical-tools/server.toml"], env={"PHYSICAL_CONFIG": "~/env.toml"})
    ctx.cli("empty PHYSICAL_CONFIG", ["doctor"], env={"PHYSICAL_CONFIG": ""})
    ctx.cli("--config with ~", ["doctor", "--config", "~/env.toml"])
    os.makedirs(ctx.path("home/.t3/scratch"))
    os.makedirs(ctx.path("home/Repos"))
    ctx.write("c.toml", "")
    ctx.cli("default roots with the scratch folder", ["doctor", "--config", "@c.toml"])
