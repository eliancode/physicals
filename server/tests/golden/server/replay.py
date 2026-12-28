#!/usr/bin/env python3
"""Run the recorded requests against any server binary and diff. Exit 0 only if every selected scenario matches."""
import difflib
import json
import os
import sys

sys.dont_write_bytecode = True
sys.path.insert(0, os.path.dirname(os.path.realpath(__file__)))
import run  # noqa: E402


def pretty(entry):
    return json.dumps(entry, indent=1, ensure_ascii=False, sort_keys=True).splitlines()


def large_keys(value):
    if isinstance(value, dict):
        if "$large" in value:
            yield value["$large"]
        for v in value.values():
            yield from large_keys(v)
    elif isinstance(value, list):
        for v in value:
            yield from large_keys(v)


def large_diff(want, got, large):
    """Where two long strings first part ways."""
    out = []
    for a, b in zip(large_keys(want), large_keys(got)):
        if a == b:
            continue
        old, new = large.get(a) or run.load_large(a), large[b]
        i = next((i for i, (x, y) in enumerate(zip(old, new)) if x != y), min(len(old), len(new)))
        out += [f"    long string differs at character {i} (expected {len(old)} chars, got {len(new)}):",
                f"      expected ...{old[max(0, i - 80):i + 120]!r}",
                f"      got      ...{new[max(0, i - 80):i + 120]!r}"]
    return out


def differences(name, got, large, args):
    path = os.path.join(run.TRANSCRIPTS, name + ".json")
    if not os.path.isfile(path):
        return ["  no transcript recorded for this scenario"]
    with open(path) as f:
        want = json.load(f)
    bad = []
    if args.c:
        import c_differences
        want, bad = c_differences.apply(name, want, large)
    for i in range(max(len(want), len(got))):
        a = want[i] if i < len(want) else None
        b = got[i] if i < len(got) else None
        if a == b:
            continue
        step = (a or b)["step"]
        lines = [f"  step {i + 1}/{len(want)} `{step}`" + (" is missing" if b is None else " is extra" if a is None else "")]
        if a is not None and b is not None:
            diff = list(difflib.unified_diff(pretty(a), pretty(b), "expected", "got", lineterm="", n=4))
            lines += ["    " + (l if len(l) < 300 else l[:300] + " …") for l in diff[:None if args.all else 60]]
            lines += large_diff(a, b, large)
        bad.append("\n".join(lines))
    if bad and not args.all and len(bad) > 3:
        bad = bad[:3] + [f"  … and {len(bad) - 3} more differing steps (--all shows them)"]
    return bad


def main():
    args = run.arguments(__doc__)
    names = run.selected(args.k)
    if args.list:
        print("\n".join(names))
        return 0
    if not names:
        print("no scenario matches")
        return 2
    failed, steps = [], 0
    for name, (entries, large, error) in run.run_all(names, args):
        # The transcript went through a file, so compare what a file would hold.
        entries = json.loads(run.dump(entries))
        bad = differences(name, entries, large, args)
        steps += len(entries)
        if error or bad:
            failed.append(name)
            print(f"FAIL {name}")
            if bad:
                print("\n".join(bad))
            if error:
                print("  the scenario stopped:\n" + error)
        else:
            print(f"  ok {name} ({len(entries)} steps)")
    print(f"\n{len(names) - len(failed)} of {len(names)} scenarios match, {steps} steps run")
    if failed:
        print("failed: " + " ".join(sorted(failed)))
        print(f"rerun one with: replay.py {args.binary} -k {sorted(failed)[0]}")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
