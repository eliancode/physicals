# Golden files: simulators (`physical-sims`, `physical-server sim`)

Recorded from the Rust reference (rattler 0.55.11, rattler_cache 0.12.6, rattler_package_streaming 0.29.0,
rattler_shell 0.29.13) on 2026-12-27. They say what the C code must do. Behaviour is kept, bugs included (see
[Odd behaviour](#odd-behaviour-that-is-kept)), unless the lead decides otherwise.

## Files

| File | Holds | A C test should |
|---|---|---|
| `catalog.json` | Every `server/sims/*.toml` as parsed, the domains, result formats, notes limit | Load the TOML files, compare the JSON |
| `validation.json` | `{name, toml, result, message, file, parsed}` per TOML entry, valid and broken | Parse `toml`, compare `result`. For `invalid` and `duplicate_id` compare `message`. For `parse` compare only the kind: the text is the Rust TOML crate's |
| `errors.json` | Each error variant and its user-facing text | Build the same error, compare the text |
| `status.json` | Store states (files, locks) and the status JSON for each | Create `files` and the lock, call status, compare `status_json` |
| `store-shapes.json` | Receipt, install record and progress file as written, byte for byte; phase names | Serialize the same values, compare bytes |
| `runs.json` | Run scenarios: script, request, started and final record | Run `script` as a simulator program, compare records after masking the varying fields |
| `pypi.json` | Name normalizing, tags, wheel ranking, entry points, resolver runs against a fake index, wheels with the tree each installs | Drive the functions with a fake index; unzip the given wheel, compare the tree |
| `source-build.json` | Source build cases (log, error, tree) and Elmer's build steps before `{…}` is filled in | Same inputs, compare |
| `virtual-packages.json` | What `VirtualPackage::detect` returned on this machine | Compare only on this machine |
| `resolved/<id>.json` | The full solution for each of the 17 engines, one package per line, **in solver order** (that is also the receipt order). `taichi.json` also has `pypi` | Install from these as lockfiles (URL + sha256). Compare a C solver as a set of `(name, version, build, subdir)` |
| `link/packages/` | Small made-up conda packages (`.conda` and one `.tar.bz2`) | Use as installer input |
| `link/<case>.json` | For each case: packages installed, `error`, the env tree (contents in hex, mode, mtime, `hardlink_of_pkgs`), `conda_meta`; `main` also the package cache and the activation | Install the same packages into the same path, compare trees |
| `real-calculix/` | One real install: env tree, cache tree, conda-meta, receipt, progress snapshots, sizes, gc and uninstall numbers | Install from `resolved/calculix.json`, compare |
| `cli.json` | `{name, args, exit, stdout, stderr}` of 69 `physical-server sim …` calls | Run the C binary against the same setup (see `golden_cli.py`), compare after the same scrubbing |

**Resolved lists are a snapshot.** conda-forge moves, so a fresh resolve gives newer builds. They also depend on the
virtual packages of this machine (glibc 2.44, linux 7.3.10, cuda 13.5, archspec zen4). In `taichi.json`, what the
environment's Python already has was taken from the conda records, not asked from a real environment.

## Varying fields and placeholders

Ignore or mask: `pid`, `pid_start_time`, `started_at`, `ended_at`, `updated_at`, `duration_s`, run ids
(`run_` + 12 hex), `installed_at`, `resolved_at`, `detected_at`, repodata shard names, mtimes recorded as `"now"`.
Placeholders: `{ROOT}`, `{SCRATCH}` (= `/tmp/physical-golden-sims`), `{SHA256}`, `{JOBS}`, `<time>`, `<secs>`, `<pid>`.
The link cases must be installed under `{SCRATCH}` exactly, or prefix replacement gives other bytes.
`store-shapes.json` and the `2026-12-08…` times in fixtures are fixed values, not masked.

## Regenerate

From `server/` (no other target dir):

```sh
cargo build --release -p physical-sims --example golden_catalog --example golden_runs \
  --example golden_pypi_source --example golden_resolve --example golden_install
cargo build --release -p physical-server
./target/release/examples/golden_catalog       # catalog, validation, errors, status, store-shapes
./target/release/examples/golden_runs          # runs (about a minute, uses time limits)
./target/release/examples/golden_pypi_source   # pypi, source-build
./target/release/examples/golden_resolve       # network; optional ids as arguments
python3 -I crates/physical-sims/examples/make_link_packages.py   # needs zstd
./target/release/examples/golden_install link  # link/*.json
./target/release/examples/golden_install real  # network; real-calculix/ (about 100 MB, removed after)
python3 -I crates/physical-sims/examples/golden_cli.py           # cli.json
```

Scratch data goes to `/tmp/physical-golden-sims`. Nothing reads the real store or config.

---

# What an install does on disk

## Store

Root: config `[sims] dir`, else `<data_dir>/sims`.

```
envs/<id>/                     conda prefix; receipt .physical-sim.json
locks/<id>.lock  runs.gate     flock files, never removed
progress/<id>.json             only while installing
installs/<id>.json             how the last attempt ended;  <id>.build.log for source builds
runs/<run_id>/run.json stdout.log stderr.log
pkgs/                          conda package cache; pypi/<wheel>; source/<sha256[..12]>-<file name>
repodata/                      channel index cache
build/<id>/{src,build}         during a source build; the empty build/ stays
```

`ensure_dirs` creates `envs pkgs repodata locks progress installs runs`. Every JSON file above is written
atomically: temp `.<name>.tmp-<pid>` beside it, write, fsync, rename, fsync the folder. Receipt, install record and
`run.json` are 2-space pretty JSON without a final newline; the progress file is compact.

## Order of an install

1. Platform supported, else `UnsupportedPlatform`.
2. `ensure_dirs`; exclusive non-blocking flock on `locks/<id>.lock` (retried every 5 ms for 100 ms), else `Busy`.
3. Installed and no `force`: `AlreadyInstalled`. Outdated and broken go on. These first three steps write no
   install record.
4. Free MB (`statvfs`, available to the user) must be >= 2 × `approx_size_mb`; then an existing env is deleted.
5. Write the first progress file; resolve; download and link.
6. If the entry has `pypi` or `source`: activate, then PyPI, then source build.
7. Smoke check. 8. Write the receipt (last). 
Always after step 4 started: remove the progress file, write `installs/<id>.json` `{started_at, ended_at, outcome:
installed|failed, error, pid}`. A failure leaves the env without receipt, so it reads as `broken`.

Progress: `{phase, packages_total, packages_done, bytes_total, bytes_done, started_at, updated_at, pid}`. Written on
forced changes (start, each phase set by our code, each PyPI package) and otherwise at most every 500 ms. Phases:
`resolving downloading linking pypi building checking`. `linking` is set when the first package is linked;
`bytes_total` is the sum of package sizes; `bytes_done` is finished plus in-flight downloads.

## Resolve

Specs parsed leniently; channel `conda-forge`, subdirs `linux-64` and `noarch`; recursive fetch of only the reachable
names (sharded repodata); this machine's virtual packages; **strict channel priority**; resolvo (highest version, then
highest build number, …). The C solver need not copy resolvo if installs use the lockfiles.

## Package cache (`pkgs/`)

- One folder per package: `<name>-<version>-<build>` (not keyed by URL), holding the unpacked archive with `info/`.
- `<folder>.lock` beside it: 8 bytes big-endian revision, then 32 bytes of the archive's sha256. First fetch leaves
  revision 2 (the revision is bumped with no hash before extracting, and the hash written after).
- `.cache.lock`: empty global flock file.
- Extract into a temp folder `.<name>…` in `pkgs/`, then rename.
- A cached folder is reused if `info/index.json` and `info/paths.json` (or `info/files`) exist and the lock's sha256
  is the wanted one; otherwise it is fetched again. File contents are not re-hashed.
- Downloads run concurrently, largest first. sha256 is checked.

## Unpacking

- `.conda`: a zip. Every member ending in `.tar.zst` (`pkg-…`, `info-…`) unpacks into the same folder;
  `metadata.json` is not written. `.tar.bz2`: one tar.
- Tar entries: mode `& 0o777` (setuid/setgid/sticky dropped), mtime = `max(header mtime, 315532800)`, symlinks and
  hard links kept, entries with `..` skipped, nothing may be written outside the folder through a link.

## `info/paths.json`

`{paths_version: 1, paths: [{_path, path_type: hardlink|softlink|directory, sha256, size_in_bytes, file_mode:
text|binary, prefix_placeholder, no_link}]}`. Only listed files are linked. Without it, read `info/files`,
`info/has_prefix` (`placeholder mode path`, or a bare path meaning text with
`/opt/anaconda1anaconda2anaconda3`) and `info/no_link`. A `directory` entry **fails the install**.

## Linking

For each file, after removing what is at the destination:

| Case | Result |
|---|---|
| has `prefix_placeholder` | new file with the prefix replaced; source mode; mtime = `info/about.json` mtime + 1 s (else now) |
| plain file | hard link to the cache file (copy if linking fails). No reflinks |
| `softlink` | new symlink, same target (even outside the prefix, with a warning), source mtime |
| `no_link` | copy, keeps mtime (a `no_link` symlink copies its target) |
| symlink source missing | skipped |

Parent folders are made (755). The env root gets `CACHEDIR.TAG` (644, 183 bytes, content in `link/main.json`) and
`conda-meta/history` (empty, 644).

**Clobbering** (two packages, one path): packages are ordered topologically by `depends` (roots and each package's
dependencies visited in name order, dependencies first; a cycle is cut preferring the edge leaving a noarch
package). The last one in that order owns the path; each loser's file is at `__clobbers__/<package name>/<path>`,
and its conda-meta entry has `_path` set to that and `original_path` to the wanted one. See `link/clobber.json`.

## Prefix replacement

New prefix = the env folder. The placeholder is searched encoded as UTF-8, UTF-16LE/BE and UTF-32LE/BE, and replaced
by the prefix in the same encoding. Where matches overlap, UTF-8 wins, then the match aligned to its code unit.

- **Binary**: inside each NUL-terminated string (terminator one code unit), replace every occurrence and pad with
  zeros before the terminator, so the length does not change. No terminator: pad at end of file. A longer prefix is
  an error: `target prefix cannot be longer than the placeholder prefix (encoding 'utf-8')`.
- **Text**: plain replacement, any length. A first line starting `#!` is special: if it contains the placeholder and
  the new prefix has a space, or if after replacing it is longer than 127 bytes, it is converted. Match
  `^(#!(?:[ ]*)(/(?:\\ |[^ \n\r\t])*)(.*))$` (path, then args). Basename `python`, `python3`, `python3.12`:
  `#!/bin/sh\n'''exec' "<path>"<args> "$0" "$@" #'''`. Else `#!/usr/bin/env <basename><args>`.
  See `link/long_prefix.json`, `link/prefix_with_space.json`.
- `paths.json` may carry precomputed offsets; they are only a shortcut with a search as fallback. Ignore them.

## noarch python

`site-packages/X` goes to `lib/python<M.m>/site-packages/X` (or the python record's `python_site_packages_path`),
`python-scripts/X` to `bin/X`, the rest stays. No `.pyc` files are made. `info/link.json`
`noarch.entry_points` (`cmd = module:func`) become `bin/<cmd>`, mode 775, `path_type: unix_python_entry_point`:

```
#!<prefix>/bin/python<M.m>
# -*- coding: utf-8 -*-
import re
import sys

from <module> import <first part of func>

if __name__ == '__main__':
<TAB>sys.argv[0] = re.sub(r'(-script\.pyw?|\.exe)?$', '', sys.argv[0])
<TAB>sys.exit(<func>())
```

If that shebang path is over 125 characters or has a space, the `#!/bin/sh` `'''exec'` form above is used.

## conda-meta

`conda-meta/<name>-<version>-<build>.json`, pretty, **mode 600**: the repodata record's fields, then `fn`, `url` (no
credentials), `channel`, `extracted_package_dir`, `requested_specs: []`, `files`, `paths_data {paths_version: 1,
paths: [{_path, path_type, no_link?, sha256, sha256_in_prefix (only if different), size_in_bytes, file_mode?,
prefix_placeholder?, original_path?}]}`, `link {source: <cache folder>, type: 1}`. Nothing in this project reads
these files back except activation-independent tools; a C installer should still write them.

## Activation

Base environment for every check, build and run: `PATH=/usr/local/bin:/usr/bin:/bin`, `SHELL=/bin/sh`, and `HOME
USER LOGNAME LANG LC_ALL TERM TMPDIR` when the host has them. Nothing else.

A bash script is made and run with exactly that environment:

1. `export PATH="<prefix>/bin:${PATH}"`, `export CONDA_SHLVL=1`, `export CONDA_PREFIX=<prefix>` (quoted as needed).
2. Variables from `etc/conda/env_vars.d/*.json` (files sorted; only string values) and from `conda-meta/state`
   `env_vars` (names upper-cased). A value with `$` is double-quoted with only `"` escaped, so it expands.
3. `. <file>` for each `etc/conda/activate.d/*.sh`, sorted. Other shells' files are skipped.

The script prints `env`, a separator, runs the above, a separator, `env`. Only variables that were added or changed
are merged into the base; `unset` has no effect. If activation fails: base with `<prefix>/bin` first on PATH and
`CONDA_PREFIX`. The script of the fixtures is in `link/main.json` (`activation_script`).

## Post-link scripts

**Not run** (`bin/.<name>-post-link.sh` is linked like any file). No pre-unlink scripts either: uninstall deletes
the folder.

## PyPI (`pypi.rs`)

Ask `bin/python -c` (60 s limit) for version, sysconfig paths, glibc and installed distributions. Breadth-first over
requirements, no backtracking: an installed (conda) distribution satisfies or errors, and its dependencies are not
followed; else the newest release all constraints allow that has a non-yanked wheel with a supported tag (lowest
rank) and a `requires_python` that admits it or cannot be parsed; prereleases only if a specifier names one; at most
200 packages. Wheels are cached in `pkgs/pypi/<file name>`, sha256 checked. Install: `Root-Is-Purelib: true` picks
purelib, else platlib; `<name>-<ver>.data/{purelib,platlib,scripts,headers,data}` go to their sysconfig folders
(headers to `include/<name>`); mode = zip mode `& 0o777` (default 644); scripts get `#!<prefix>/bin/python` in place
of `#!python…` and mode 755; `INSTALLER` = `physical-server\n`; `console_scripts` and `gui_scripts` become mode 755
scripts (text in `pypi.json`). No RECORD rewrite, no `.pyc`. Receipt lines have `build: "pypi"`.

## Source build (`source.rs`)

Archive to `pkgs/source/`, reused if its sha256 matches; a wrong hash writes nothing. `build/<id>` is emptied, the
archive (`.tar.gz .tgz .zip`, no escaping paths) unpacked to `src/`; the source root is the single top folder, else
`src/`. Each step runs without a shell, `{src} {build} {prefix} {jobs}` filled in, program from `<prefix>/bin` if it
exists there, cwd `build/<id>/build`, the activated environment only, 3 h limit, output appended to
`installs/<id>.build.log` after `\n==> step N: <command>\n`. A failure reports the last 30 log lines. `build/<id>` is
deleted either way. Receipt line `build: "source"`.

## Smoke check and receipt

The check program (looked up in the activated PATH) runs in its own process group, stdin null, 120 s, then SIGKILL
to the group. Text = stdout then stderr; it passes if it contains `expect` (exit code ignored). Failure shows the
last 20 lines.

Receipt: `{id, catalog_version, specs, packages: [{name, version, build, url, sha256}], installed_at, check_output
(first 2000 characters), size_bytes, exclusive_bytes}`. `size_bytes` counts each inode in the env once (symlinks
count as themselves); `exclusive_bytes` only inodes whose link count is fully inside the env.

## Status, uninstall, gc, verify

- `installing`: progress file and lock file exist and a shared lock is refused. Otherwise from files: no env folder
  `not_installed`; no, unreadable or foreign receipt `broken`; same version and specs `installed`; else `outdated`.
- `system_copy`: first `system_programs` entry (outer loop) found as an executable file on the host PATH (inner),
  skipping the store.
- `uninstall`: exclusive lock; returns the exclusive bytes; deletes the env and progress file.
- `gc`: refused only while some `progress/<id>` has an exclusively held lock; deletes `pkgs/` and `repodata/`;
  returns the bytes no env still links.
- `verify`: shared lock; runs the check again; changes nothing.

## Runs

Checks in order: known simulator, purpose, status (outdated only warns), bare program name, allowed, executable in
`bin`, absolute existing cwd, time limit in (0, 86400] (default 600), shared lock, receipt, environment, scan of cwd,
`runs.gate` (blocking flock) with the parallel count. Then `run_<12 hex>`, spawn in a new process group, env
cleared, stdin null. Stop: SIGTERM to the group, up to 10 s while the leader or group lives, then SIGKILL. A running
record whose pid and start time (`/proc/<pid>/stat` field 22) are gone reads as lost. Log tail: last 256 KiB (drop a
cut first line), last 40 lines, 400 characters each, lossy UTF-8. Changed files: depth <= 6, <= 20000 entries, skip
`.git`, regular files whose mtime or size differ, sorted by path component, at most 200.

## Odd behaviour that is kept

- A cancel from another process can overwrite the owner's final record with `cancelled`, losing exit code, signal,
  duration and changed files; if the owner writes later, the state can end as `failed`.
- `gc` is allowed while a run is going.
- A timed-out program that exits 0 on SIGTERM is `timed_out` with `exit_code: 0`. A child that ignores SIGTERM
  delays the final record by 10 s.
- `directory` entries in `paths.json` fail the install.

## Not recorded

A real noarch-python, PyPI or source (Elmer) install: only synthetic ones. `sim result` beyond `--help` (belongs to
`physical-sim-results`). Precomputed prefix offsets, `python_site_packages_path`, `conda-meta/state`: from reading
the source only.
