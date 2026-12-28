#!/usr/bin/env python3
"""Record the golden transcripts from a server binary (the Rust reference). See README.md."""
import gzip
import os
import sys

sys.dont_write_bytecode = True
sys.path.insert(0, os.path.dirname(os.path.realpath(__file__)))
import run  # noqa: E402


def main():
    args = run.arguments(__doc__)
    names = run.selected(args.k)
    if args.list:
        print("\n".join(names))
        return 0
    os.makedirs(run.BLOBS, exist_ok=True)
    failed = []
    for name, (entries, large, error) in run.run_all(names, args):
        if error:
            failed.append(name)
            print(f"FAIL {name}: not written\n{error}")
            continue
        for key, text in large.items():
            with open(os.path.join(run.BLOBS, key + ".gz"), "wb") as f:
                f.write(gzip.compress(text.encode(), 9, mtime=0))
        with open(os.path.join(run.TRANSCRIPTS, name + ".json"), "w") as f:
            f.write(run.dump(entries))
        print(f"  ok {name}: {len(entries)} steps")
    if not args.k and not failed:
        prune()
    print(f"{len(names) - len(failed)} recorded, {len(failed)} failed")
    return 1 if failed else 0


def prune():
    """After a full recording, drop transcripts and large strings nothing refers to."""
    used = ""
    for f in os.listdir(run.TRANSCRIPTS):
        if f.endswith(".json"):
            path = os.path.join(run.TRANSCRIPTS, f)
            if f[:-5] not in run.SCENARIOS:
                os.remove(path)
            else:
                used += open(path).read()
    for f in os.listdir(run.BLOBS):
        if f[:-3] not in used:
            os.remove(os.path.join(run.BLOBS, f))


if __name__ == "__main__":
    sys.exit(main())
