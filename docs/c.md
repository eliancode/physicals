# Written in C

The server and the CAD program were rewritten from Rust and Python to C on 2026-12-27 and 28. This is why things are
the way they are, and what changed on the way.

Not ours, on purpose: OpenCASCADE, OrcaSlicer and the simulation engines. The CAD cards are still HTML.

## Decisions

| Decision | Why |
|---|---|
| C23 with Clang. GCC must build it too, without warnings | The fastest to compile and to run of what was measured: Clang's debug builds take less than half of GCC's time |
| One Makefile. `-O0` for development, `-O2 -march=native` for releases | Nothing to install, and releases are built on the computer that runs them |
| Two libraries: SQLite (one C file, in `server/vendor/`) and OpenSSL (from the system). The rest is ours: JSON, TOML, XML, HTTP, WebSocket, MQTT, zlib, zstd, bzip2, zip, tar, PNG | SQLite holds the event log, and encryption is not something to write ourselves. A new library needs a reason written down here |
| Agents write parts in C with `cad.h`, on top of OpenCASCADE | One language, no Python to install, and a small part builds in a tenth of a second. OpenCASCADE is C++, so one thin C++ layer (`occ_*.cc`) sits under our C |
| Simulators are installed from lockfiles, without a solver | The catalog is fixed and every install is the same. New versions need a new lockfile, made with a developer tool ([simulation.md](simulation.md)) |
| Threads and blocking calls, no event loop | One person's workshop has a handful of connections. It is the simplest C to read and to get right |
| One table per struct gives reading, writing and copying (`base/json.h`) | Nobody writes the same twenty fields three times |
| G-code the checks cannot read is refused, not skipped | A skipped line can move the machine |

## Three systems

Windows and macOS were added on 2026-12-31. It is one source, native on each: no WSL, no Cygwin, no container.

| Decision | Why |
|---|---|
| The code is written against POSIX. On Windows, `server/src/win/` provides the part of POSIX it uses, on top of Windows's own calls: files, sockets, threads' extras, `poll` | Few files know about Windows, and the rest stay as they were. A portability library would be a dependency in the place of 2,000 lines |
| A file that ends in `_linux`, `_mac`, `_posix` or `_win` is only built there. `#ifdef` stays for single lines | What differs is in one place per system: processes, services, notifications, activating a simulator |
| Paths have forward slashes inside the program. What comes from outside (a person, an agent, the environment) is turned once, where it comes in | One form to compare, to check against `roots` and to store. Windows takes both |
| Windows builds with MSYS2's CLANG64: Clang, the C runtime every Windows has, and a packaged OpenCASCADE | The same compiler and Makefile as elsewhere. Visual Studio would need a second build system and has no C23 `#embed` |
| `physical-server install` does on macOS and Windows what `deploy/install.sh` does on Linux | No scripts in a language those systems lack, and tested like the rest |
| The server runs as the person: a launch agent on macOS, a program started at login on Windows, with a small keeper that starts it again after a crash | A Windows service runs as another user, without the person's files, desktop or OrcaSlicer, and needs administrator rights to install |
| No updater there | `physical-update` is built on systemd. Three commands do it by hand; a real one can follow when somebody misses it |

Numbers come out the same: floating point is not contracted (`-ffp-contract=off`), and where the CAD kernel gives equal
walls or pieces in another order, the report sorts them.

Tests are the same files too. A test that needs another program starts itself in a role (`PROCESS(name)` in `test.h`),
because Windows has neither `fork` nor shell scripts. Files named `_posix` are the exceptions.

## How the C code is written

- `server/src/<component>/`. The headers are the contract between components; tests are in `server/tests/<component>/`.
- Plain functions and structs. A function pointer table only where there is more than one implementation. No macros
  that hide control flow, beyond those in `base/base.h`.
- Names say what a thing is. Comments say why, not what. Files stay around 1000 lines at most.
- Memory comes from arenas: a request, a file or a run has one, and it is freed as a whole.
- Everything that comes from outside (files, network, agents' input) is checked before it is used as a size or index.
- A buffer grows, or the input is refused. Nothing is silently cut off.
- State shared between threads names its mutex.
- No warnings from Clang, GCC or clang-tidy. Tests run under the address and undefined-behaviour sanitizers, and
  parsers of outside input also get mutated and cut-off input.
- A crash in the server ends it, and the system starts it again. What can crash through no fault of ours (the CAD kernel,
  the slicer, simulators, plugins) runs in processes of its own.

## The CAD library

| File | What it is |
|---|---|
| `src/cad/cad.h` | What agents write parts with. Its first 140 lines are the reference `cad_guide` gives them |
| `src/cad/occ.h`, `occ_*.cc` | OpenCASCADE seen from C. The only C++ |
| `src/cad/internal.h` | Who offers what inside `physical-cad` |

`physical-cad build` compiles the part with the system's `cc` (on Windows with the Clang that built the server), loads
it in a child process and runs it there. When the
kernel crashes or hangs, the parent still answers, and names the last call and its line. The letters in pictures are the
font Aileron ("No Rights Reserved.", says its name table), drawn by our own code.

## Checked against the Rust server

The old server's behaviour is recorded in [server/tests/golden](../server/tests/golden/README.md), and the tests compare
the C code with it. An installed server's data, `server.toml` and event log are read as they are.

These differ on purpose:

- **Unreadable G-code.** Rust ignored moves such as `G1X999`, `G01 X999` or `N7 G1 X999`, so a file that drives the
  head off the bed passed all checks.
- **`G92 X/Y/Z`.** Rust checked the file's numbers, not where the machine goes after its origin was shifted.
- **Heating after the print** was not checked.
- **The bed.** A job the server did not see from start to end now cancels a scheduled start. The same finished job as at
  the confirmation stays valid, also when the printer was out of reach for up to 2 minutes.
- **`listen`** refuses `::ffff:0.0.0.0` and `::%…`, which can reach beyond this computer.
- **HTTP** refuses a request with both `Content-Length` and `Transfer-Encoding`, refuses a too large body at once, and
  ends slow or idle connections (head 30 s, body 30 s without data, idle 5 min). There is no cleartext HTTP/2.
- **Simulations.** Cancelling from another process no longer overwrites a finished run's record, and the cache cannot be
  cleaned during a run.
- **Hostile files.** XML stops at 256 levels, and everything that unpacks has a limit.

Known and kept:

- **Open:** a rerun of the same file from the printer's screen while the server is down looks identical, so a scheduled
  start can still print onto it. The CC2's print history (call 1036, `begin_time`) could close that.
- A CC2 that accepts a connection and never answers reads as offline, but its link counts as up for 30 to 60 s.
- One line that is not UTF-8 ends a plugin.
- OrcaSlicer versions are sorted by name, so 2.5 wins over 2.10.
- A timed-out simulation can report exit code 0.
