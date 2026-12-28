#!/usr/bin/env python3
"""Records stdout, stderr and the exit code of `physical-server sim ...` against temporary stores.

Run after `cargo build --release -p physical-server`: python3 -I golden_cli.py
The child gets a cleared environment whose HOME, config and data folder are all under /tmp/physical-golden-sims/cli,
so it cannot see the real store. No command here installs anything or uses the network."""

import json, os, re, shutil, subprocess

HERE = os.path.dirname(os.path.abspath(__file__))
SERVER = os.path.join(HERE, "../../../target/release/physical-server")
OUT = os.path.join(HERE, "../../../tests/golden/sims/cli.json")
ROOT = "/tmp/physical-golden-sims/cli"
CONFIG = ROOT + "/server.toml"
ENV = {"HOME": ROOT + "/home", "XDG_CONFIG_HOME": ROOT + "/home/.config", "PATH": ROOT + "/nopath", "LANG": "C.UTF-8"}
results = []


def write(path, text, mode=0o644):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "w") as f:
        f.write(text)
    os.chmod(path, mode)


def fresh(config='data_dir = "%s/data"\n' % ROOT):
    shutil.rmtree(ROOT, ignore_errors=True)
    os.makedirs(ROOT + "/nopath")
    os.makedirs(ROOT + "/work")
    write(CONFIG, config)


def scrub(text):
    text = text.replace(ROOT, "{ROOT}")
    text = re.sub(r"run_[0-9a-f]{12}", "run_<id>", text)
    text = re.sub(r"\d{4}-\d\d-\d\d[T ]\d\d:\d\d(:\d\d(\.\d+)?(Z|\+00:00)?)?", lambda m: m.group(0) if m.group(0).startswith("2026-12-08") else "<time>", text)
    text = re.sub(r"(duration +)\S+ s\b", r"\1<secs> s", text)
    text = re.sub(r'("(pid|pid_start_time|duration_s)": )[0-9.]+', r'\1"<\2>"', text)
    text = re.sub(r"\b\d+\.\d s\b(?=  \{ROOT\})", "<secs> s", text)
    return text


def run(name, *args, config=CONFIG, stdin="", cwd=None):
    cmd = [SERVER, "sim", *args]
    if config and "--help" not in args:
        at = cmd.index("--") if "--" in cmd else (cmd.index("--supervise") if "--supervise" in cmd else len(cmd))
        # `run` passes everything after the program to it, so options go before the program.
        at = 3 if len(args) and args[0] == "run" else at
        cmd[at:at] = ["--config", config]
    p = subprocess.run(cmd, env=ENV, input=stdin.encode(), stdout=subprocess.PIPE, stderr=subprocess.PIPE, cwd=cwd or ROOT + "/work", timeout=60)
    results.append({"name": name, "args": ["sim", *args], "exit": p.returncode, "stdout": scrub(p.stdout.decode()), "stderr": scrub(p.stderr.decode())})
    return p


def fake_install(sim, version, specs, script="#!/bin/sh\necho 'This is Version 2.24'\n"):
    env = ROOT + "/data/sims/envs/" + sim
    write(env + "/bin/ccx", script, 0o755)
    write(env + "/.physical-sim.json", json.dumps({"id": sim, "catalog_version": version, "specs": specs, "packages": [], "installed_at": "2026-12-08T10:00:00+00:00", "check_output": "x", "size_bytes": 90000000, "exclusive_bytes": 30000}, indent=2))


PURPOSE = ["--question", "Does it hold?", "--decision", "Else add a rib.", "--assumptions", "20 N, base fixed."]

# --- an empty store ---
fresh()
for sub in [None, "list", "info", "install", "uninstall", "verify", "run", "runs", "status", "cancel", "gc", "result"]:
    run("help_" + (sub or "sim"), *([sub] if sub else []), "--help")
run("list", "list")
run("list_json", "list", "--json")
run("list_domain_fea", "list", "--domain", "fea")
run("list_domain_unknown", "list", "--domain", "nope")
run("list_installed_none", "list", "--installed")
run("list_installed_none_json", "list", "--installed", "--json")
for sim in ["calculix", "taichi", "elmer"]:
    run("info_" + sim, "info", sim)
run("info_calculix_json", "info", "calculix", "--json")
run("info_unknown", "info", "nastran")
run("install_without_tty", "install", "calculix")
run("install_unknown", "install", "nastran", "--yes")
run("install_no_ids", "install")
run("uninstall_without_tty", "uninstall", "calculix")
run("uninstall_not_installed", "uninstall", "calculix", "nastran", "--yes")
run("verify_not_installed", "verify", "calculix")
run("runs_empty", "runs")
run("runs_empty_json", "runs", "--json")
run("status_unknown_run", "status", "run_nothere0001")
run("status_bad_id", "status", "../x")
run("cancel_unknown_run", "cancel", "run_nothere0001")
run("run_not_installed", "run", *PURPOSE, "calculix", "ccx")
run("run_without_purpose", "run", "calculix", "ccx")
run("unknown_subcommand", "frobnicate", config=None)
run("gc_empty", "gc")
left = sorted(os.path.relpath(os.path.join(d, n), ROOT) for d, ds, fs_ in os.walk(ROOT + "/data") for n in ds + fs_)
results.append({"name": "files_in_data_dir_after_all_of_the_above", "files": left})

# --- config ---
run("config_missing_file", "list", config=ROOT + "/absent.toml")
for name, text in [("config_bad_parallel", "[sims]\nmax_parallel_runs = 0\n"), ("config_relative_dir", '[sims]\ndir = "rel"\n'), ("config_unknown_key", "[sims]\nnope = 1\n")]:
    write(ROOT + "/bad.toml", text)
    run(name, "list", config=ROOT + "/bad.toml")

# --- a store with a stand-in install ---
fresh()
fake_install("calculix", "2.24", ["calculix ==2.24"])
fake_install("su2", "8.4.0", ["su2 ==8.4.0"])
os.makedirs(ROOT + "/data/sims/envs/gmsh")
run("fake_list", "list")
run("fake_list_installed", "list", "--installed")
run("fake_list_installed_json", "list", "--installed", "--json")
for sim in ["calculix", "su2", "gmsh"]:
    run("fake_info_" + sim, "info", sim)
run("fake_info_json", "info", "calculix", "--json")
run("fake_install_already", "install", "calculix", "--yes")
run("fake_verify", "verify", "calculix")
run("fake_run", "run", *PURPOSE, "calculix", "ccx", "-i", "beam")
run("fake_run_program_not_allowed", "run", *PURPOSE, "calculix", "rm")
run("fake_runs", "runs")
run("fake_runs_json", "runs", "--json")
rid = sorted(os.listdir(ROOT + "/data/sims/runs"))[0]
run("fake_status", "status", rid)
run("fake_status_json", "status", rid, "--json")
run("fake_cancel_finished", "cancel", rid)
write(ROOT + "/data/sims/envs/calculix/bin/ccx", "#!/bin/sh\necho partial; echo oops >&2; exit 2\n", 0o755)
run("fake_run_fails", "run", *PURPOSE, "calculix", "ccx")
run("fake_verify_fails", "verify", "calculix")
write(ROOT + "/data/sims/envs/calculix/bin/ccx", "#!/bin/sh\nsleep 30\n", 0o755)
run("fake_run_times_out", "run", *PURPOSE, "--timeout", "1", "calculix", "ccx")
run("fake_run_timeout_zero", "run", *PURPOSE, "--timeout", "0", "calculix", "ccx")
p = run("fake_run_detach", "run", *PURPOSE, "--detach", "calculix", "ccx")
detached = p.stdout.decode().split()[1]
run("fake_status_running", "status", detached)
run("fake_uninstall_while_running", "uninstall", "calculix", "--yes")
run("fake_cancel_running", "cancel", detached)
run("fake_uninstall", "uninstall", "calculix", "su2", "gmsh", "--yes")
run("fake_gc", "gc")

with open(OUT, "w") as f:
    json.dump(results, f, indent=1)
    f.write("\n")
shutil.rmtree(ROOT, ignore_errors=True)
print(len(results), "cases")
