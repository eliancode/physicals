# Golden server tests

The behaviour of the Rust server seen from outside (HTTP, WebSocket, `/viewer`, `/mcp`, CLI, config files), recorded
as transcripts. `replay.py` sends the same requests to any server binary and diffs the answers. Python 3, standard
library only.

## Run

The printer plugin is built from the Rust tree once; every run needs it, also against the C server.

```sh
cd server
cargo build --release -p physical-device --example mock_printer_plugin

# the C server (`make` builds build/physical-server, and build/physical-cad where OpenCASCADE is installed)
tests/golden/server/replay.py build/physical-server --c

# the Rust server, the reference
cargo build --release -p physical-server
tests/golden/server/replay.py target/release/physical-server
```

The first argument is any server binary. Exit status: 0 all selected scenarios match, 1 some differ, 2 nothing was
selected or bad arguments. `record.py <binary>` rewrites the transcripts and is for the Rust server only.

Do not start a server or pick a port yourself. Every scenario starts its own, on a free port the kernel picks (never
7878), so several people can run replay at once. To check a server that is already running is not possible, on purpose.

## Run a part

`-k` takes a glob or a substring of a scenario name and can be repeated. `--list` needs the same arguments as a run.

```sh
tests/golden/server/replay.py build/physical-server --c -k stream_ -k health_and_routing --all
```

| `-k` | Covers | The server needs, beyond starting and `/health` |
|---|---|---|
| `cli_help`, `cli_print_schema` | help, bad arguments, the schema | the CLI only |
| `config_` | good and broken config files, path defaults | config loading, `doctor`, `run` |
| `cli_` | every subcommand | doctor, health, allow-roots, print-log, sim; `cli_doctor*` also `physical-cad` beside the binary (`--c`) |
| `health_and_routing`, `methods_head_options`, `blobs`, `spools` | plain HTTP | HTTP API, event log, blobs |
| `devices` | printer status, dead and broken plugins | the plugin protocol |
| `queue_and_requests`, `start_next_errors` | queue over HTTP | plugin, print service |
| `stream_` | the WebSocket stream | stream, event log (`stream_unknown_rows_skipped` edits `events.sqlite`) |
| `mcp_`, `briefing` | the protocol, `tools/list`, resources | `/mcp`, the viewer page |
| `tool_`, `permissions_` | every tool | `/mcp` and the tool; `tool_cad*` the CAD worker, `tool_slice*` the slicer, both stubbed |
| `print_`, `desktop_`, `scheduled_`, `restart_`, `cancel_`, `time_lapse` | a print from filing to done | nearly everything: plugin, MCP, queue, notifications |
| `viewer_`, `tailscale`, `demo_mode` | `/viewer/*`, the second listener, `run --demo` | card routes; `tailscale` binds 127.0.0.2 |
| `sims_` | simulation engines | the sim store; the engine is a script the scenario writes |

A scenario counts as ready when `GET /health` answers with `event_seq` >= 2 within 20 s (the server's start and the
printer's first state). A server without a working plugin driver fails most scenarios there.

| Option | Meaning |
|---|---|
| `-k PATTERN` | only matching scenarios (glob or substring; repeatable) |
| `--list` | list the scenarios |
| `--all` | show every differing step, not only the first three |
| `--plugin PATH` | the printer plugin binary (default `server/target/release/examples/mock_printer_plugin`) |
| `-j N` | scenarios at once (default 6) |
| `--keep` | keep each scenario's temp folder (config, data, `server.log`) |
| `--c` | `replay.py`: the C server, with the intended differences listed in `c_differences.py` |

A full run takes about 20 seconds. `record.py` without `-k` also deletes transcripts that no scenario uses.

## Files

| File | Holds |
|---|---|
| `record.py`, `replay.py`, `run.py` | the two commands and what they share |
| `harness.py` | throwaway server, HTTP and WebSocket clients, normalisation |
| `scenarios/http_api.py` | `/health`, `/api/versions`, `/v1/*`, methods, CORS, malformed requests |
| `scenarios/stream.py` | the WebSocket stream |
| `scenarios/mcp.py` | the MCP protocol, `tools/list`, resources |
| `scenarios/tools.py` | every tool, permission modes, `cad_*` and `slice_model` against stubs |
| `scenarios/printing.py` | the print flow, queue, schedules, failures, restarts, filament |
| `scenarios/viewer.py` | `/viewer/*`, the queue card, the Tailscale listener |
| `scenarios/sims.py`, `cli.py`, `config.py` | simulation engines, CLI subcommands, 18 good and 46 broken config files |
| `transcripts/<scenario>.json` | one line per step; `transcripts/large/` holds long strings, gzipped |
| `printer.py` | wraps the example plugin so a scenario can change status or inject faults |
| `stubs/`, `fixtures/` | fake `notify-send`, `systemctl`, `tailscale`, Orca, CAD worker; one G-code file |
| `c_differences.py`, `stubs/physical-cad` | for `--c` |

## Isolation

Each scenario gets its own temp folder (data, `HOME`, `XDG_CONFIG_HOME`, `TMPDIR`), a free port that is never 7878, an
environment built from nothing (no session bus, no display) and a `PATH` with only the stubs and `python3`. The one
printer is the mock. `health` is refused unless it points at the test server.

## What varies between runs

These are replaced by placeholders before comparing; everything else must match exactly.

Ids (`<preq-1>`, the same id gets the same name everywhere), times near today, millisecond timestamps, uptime, free
disk, durations, versions, process ids, ports, temp and checkout paths, the card token and the workbench version (a
hash of a page that holds the port). Floats are compared as written. `Date` and `Content-Length` are dropped; that the
length matches the body is checked.

On the stream, status ticks and logged events use separate channels, so `take()` puts ticks first and keeps the order
within each kind.

Also not the same every run:

- How long a step takes. The server polls printers every 10 s and works the queue every 5 s; scenarios wait for the
  result, not for a time. `health_and_routing` and `devices` are quick except where they wait for such a poll.
- Status ticks and log rows on the stream (see above).

## Traps

- `printer.py` needs `physical-device/examples/mock_printer_plugin.rs`. Port or keep it before deleting the Rust tree.
- Under very heavy load (load average above 20) timing-based scenarios can fail, for example `devices_plugin_dies`,
  which gives the plugin 1.5 s. Rerun them with `-j 1`.
- The Rust server can exit before a stream has sent its 1001 close frame. The shutdown scenario holds a request open so
  the frame is always sent.
- Python's `re` holds the GIL. A slow pattern over the 200 kB card page stalls every scenario and looks like a server
  hang.
- A step that waits for a printer state must wait until it is logged too (`wait_device` does).

## Not covered

- Stream close 1013 (a client that lags behind the broadcast buffer).
- `health` with the default address, which would ask the real server.
- Installing a real simulation engine, and `sim install`, `uninstall`, `verify`, `clean` on the CLI.
- A printer snapshot or time-lapse that succeeds (the plugin protocol offers neither); only refusals are recorded.
- `show_simulation` and `install_simulator` succeeding.
- HTTP `device_unreachable`, `device_refused`, `not_supported`: no route I found can return them.
