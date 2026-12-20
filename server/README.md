# physical-tools server

The Rust server of physical-tools. Overview: [../README.md](../README.md). Design and decisions:
[../docs/architecture.md](../docs/architecture.md), [../docs/safety.md](../docs/safety.md). Install:
[docs/install.md](docs/install.md). One Cargo workspace, one binary.

```
cargo build --release -p physical-server
PHYSICAL_CONFIG=path/to/server.toml ./target/release/physical-server run     # or: physical-server run --demo
physical-server health      # one-screen summary of a running server
physical-server doctor      # config, data dir, project roots, orca/python3/tailscale, the simulation store
physical-server sim list    # simulation engines: list, info, install, run, runs, status, cancel, result (sim --help)
physical-server print-log   # the opt-in, local-only print log, one line per print (off unless [print_log] enabled = true)
physical-server print-schema  # JSON Schema of the HTTP API and event types
deploy/install.sh [--enable]   # systemd user service
```

Config: `~/.config/physical-tools/server.toml` (see `crates/physical-server/src/config.rs`). It listens on `127.0.0.1:7878`
and, with `tailscale = true`, on the tailnet address. Never `0.0.0.0`. `roots` lists the folders agents may use
(default `~/Repos` and T3 Code's `~/.t3/scratch`), and `[permissions] mode` (default `plan`) sets what they may do without a refusal.

- `[sims] dir` is where simulation engines are installed (default `<data_dir>/sims`). `max_parallel_runs` (default 2,
  1 to 16) limits the runs at once, across agents and the CLI.
- `[print_log] enabled = true` turns on the [print log](../docs/print-log.md): a local record of each print, with photos
  if `photos = true`. Off by default, and never sent anywhere. `agent_summary = true` also has the agent's cheapest
  model (`summary_model`) write each print's data summary and lets the agent ask you to measure; see the doc for what
  that sends to the model's provider.

Agents run in T3 Code, which connects to the MCP endpoint at `http://127.0.0.1:7878/mcp` (Streamable HTTP, JSON
only). Docs: [docs/api-v1.md](docs/api-v1.md), [docs/device-plugin-protocol.md](docs/device-plugin-protocol.md).

| Crate | What it does |
|---|---|
| `physical-types` | the contract: ids, events, permissions, print-request state machine, API bodies |
| `physical-store` | SQLite append-only event log, content-addressed blob store |
| `physical-device`, `physical-device-cc2` | the device standard, registry, plugin driver, fake printer; the Elegoo CC2 driver |
| `physical-gcode` | G-code analysis and the safety checks |
| `physical-printing` | print requests, queue, filament, one job per printer |
| `physical-workers` | supervised worker pool, OrcaSlicer wrapper with 50 vendored printer preset families |
| `physical-sims` | simulation engines: the catalog (`sims/*.toml`), the store, the installers (conda-forge with rattler, PyPI wheels, source builds), runs |
| `physical-sim-results` | reads solver output (VTK, CalculiX `.frd`, the JSON result format, CSV) into what the simulation card draws |
| `physical-tools` | agent tools, permission check at each call, the MCP endpoint (`/mcp`) |
| `physical-api`, `physical-server` | HTTP + WebSocket API; the binary, config, health, systemd unit |

Calling the agent back when its print moves in the queue or ends: `file_print_request` and `start_print` take `notify_thread_id`; `crates/physical-server/src/notify.rs`
sends that thread a message through `t3 thread send` (config `[notify] t3_cli`, default `~/.t3/bin/t3`; the pending
watches are `print-callbacks.json` in the data dir). Why: [../docs/agents.md](../docs/agents.md#calling-the-agent-back-when-a-print-ends).

Agents report complaints and feature requests with `file_feedback` (and read them with `list_feedback`); they are appended to `feedback.jsonl` in the data
dir (default `~/.local/share/physical-tools/`), one JSON object per line. Why:
[../docs/agents.md](../docs/agents.md#complaints-and-feature-requests).

The memory of the physical world (`record_observation`, `recall_observations`, and the server's own line for every
print that ends, `crates/physical-server/src/memory.rs`) is `observations.jsonl` in the same data dir. Why:
[../docs/agents.md](../docs/agents.md#the-memory-of-the-physical-world).

Simulation: `sims/` holds one TOML file per engine, compiled into the binary and checked by a test. Commands and the
store: `physical-server sim --help`. Why and how: [../docs/simulation.md](../docs/simulation.md).

Other parts: `briefing.md` (what an agent reads before physical work, via the `physical_briefing` tool),
`instructions.md` (the short MCP `instructions` every session with the server carries), `apps/viewer.html` (the
workbench for models, layers, printer status, filament and the queue, an MCP App at `ui://physical/viewer`), `apps/card.html` (the shell a chat saves, which keeps the workbench current),
`workers/cad/` (the build123d CAD worker).

Run `uv run --with playwright python apps/test_viewer.py` with Chromium on `PATH` to check the embedded app. The
tests use a sandboxed mock host and intercept queue requests. The 3D test needs access to three.js on jsDelivr.

## Status

`cargo test --workspace` passes. Checked on a real machine and a real Elegoo CC2: `cad_build`, `slice_model` (OrcaSlicer
2.5.2, stock CC2 presets), `file_print_request` (all 13 G-code checks), the viewer rendering that G-code, a read-only
status of the printer, and one complete print through `start_print` (upload, start, end, filament deducted).
**Not yet checked:** pause, resume and stop on the printer, tailnet binding.

Known gaps: no project system; re-parsing is cached for the last 4 previews only. See
[../docs/roadmap.md](../docs/roadmap.md).
