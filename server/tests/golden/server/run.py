"""What record.py and replay.py share: running scenarios and storing transcripts."""
import argparse
import concurrent.futures
import fnmatch
import gzip
import hashlib
import json
import os
import sys
import traceback

sys.dont_write_bytecode = True
HERE = os.path.dirname(os.path.realpath(__file__))
sys.path.insert(0, HERE)

from harness import SERVER_DIR, Ctx  # noqa: E402
from scenarios import SCENARIOS  # noqa: E402

TRANSCRIPTS = os.path.join(HERE, "transcripts")
BLOBS = os.path.join(TRANSCRIPTS, "large")
LARGE = 6000


def arguments(description):
    p = argparse.ArgumentParser(description=description)
    p.add_argument("binary", help="the server binary under test")
    p.add_argument("-k", action="append", metavar="PATTERN", help="only scenarios matching (glob or substring)")
    p.add_argument("--plugin", default=os.path.join(HERE, "../device/plugin.py"),
                   help="the example printer plugin (default: %(default)s)")
    p.add_argument("-j", type=int, default=6, help="scenarios at once (default 6)")
    p.add_argument("--keep", action="store_true", help="keep each scenario's temp folder and print it")
    p.add_argument("--list", action="store_true", help="list the scenarios")
    p.add_argument("--all", action="store_true", help="show every differing step, not only the first three")
    p.add_argument("--c", action="store_true", help="the C server: .c parts, stubs/physical-cad, c_differences.py")
    args = p.parse_args()
    for f in (args.binary, args.plugin):
        if not os.path.isfile(f):
            p.error(f"no such file: {f}")
    return args


def selected(patterns):
    names = sorted(SCENARIOS)
    if not patterns:
        return names
    return [n for n in names if any(fnmatch.fnmatch(n, p) or p in n for p in patterns)]


def shrink(value, large):
    """Move long strings out of the transcript, so a tool list or a page is stored once."""
    if isinstance(value, dict):
        return {k: shrink(v, large) for k, v in value.items()}
    if isinstance(value, list):
        return [shrink(v, large) for v in value]
    if isinstance(value, str) and len(value) > LARGE:
        key = hashlib.sha256(value.encode()).hexdigest()[:24]
        large[key] = value
        return {"$large": key, "chars": len(value)}
    return value


def run_one(name, args):
    """-> (entries, large strings, error or None)"""
    ctx = Ctx(args.binary, args.plugin, None, args.keep, args.c)
    error = None
    try:
        SCENARIOS[name](ctx)
    except Exception:
        error = traceback.format_exc(limit=-4)
        log = ctx.read("server.log").decode(errors="replace")[-1500:]
        if log:
            error += "server log ends:\n" + log
    finally:
        ctx.close()
    if args.keep:
        print(f"{name}: kept {ctx.tmp}")
    large = {}
    return [shrink(e, large) for e in ctx.entries], large, error


def run_all(names, args):
    with concurrent.futures.ThreadPoolExecutor(args.j) as pool:
        futures = {pool.submit(run_one, n, args): n for n in names}
        for f in concurrent.futures.as_completed(futures):
            yield futures[f], f.result()


def dump(entries):
    return "[\n" + ",\n".join(json.dumps(e, ensure_ascii=False, sort_keys=True) for e in entries) + "\n]\n"


def load_large(key):
    with gzip.open(os.path.join(BLOBS, key + ".gz"), "rt") as f:
        return f.read()
